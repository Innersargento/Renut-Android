#include "adpf.h"
#include "platform/log.h"
#include "platform/settings.h"

#include <dirent.h>
#include <pthread.h>
#include <sys/resource.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <vector>


#include "plume/frame_pacing.h"



// The kernel's swap path calls this when set (command_processor.cpp).
extern "C" void (*renut_frame_hook)();

namespace renut::adpf {
namespace {

// NDK types, opaque. The entry points are looked up at run time: the app still runs on
// API 28, where none of this exists.
struct Manager;
struct Session;
struct ThermalManager;
struct WorkDuration;

struct Api {
  Manager* (*get_manager)() = nullptr;
  Session* (*create_session)(Manager*, const int32_t*, size_t, int64_t) = nullptr;
  int64_t (*preferred_rate)(Manager*) = nullptr;
  int (*update_target)(Session*, int64_t) = nullptr;
  int (*report_actual)(Session*, int64_t) = nullptr;
  void (*close_session)(Session*) = nullptr;
  int (*set_threads)(Session*, const int32_t*, size_t) = nullptr;  // API 34
  // API 35: a report with the CPU and GPU parts of the work.
  WorkDuration* (*work_create)() = nullptr;
  void (*work_release)(WorkDuration*) = nullptr;
  void (*work_set_start)(WorkDuration*, int64_t) = nullptr;
  void (*work_set_total)(WorkDuration*, int64_t) = nullptr;
  void (*work_set_cpu)(WorkDuration*, int64_t) = nullptr;
  void (*work_set_gpu)(WorkDuration*, int64_t) = nullptr;
  int (*report_work)(Session*, WorkDuration*) = nullptr;
  ThermalManager* (*thermal_acquire)() = nullptr;
  float (*thermal_headroom)(ThermalManager*, int) = nullptr;
};

constexpr size_t kMaxThreads = 6;
// A thread must have used this share of a core over the scan window to count as carrying the game.
constexpr double kBusyShare = 0.08;
constexpr int64_t kScanSeconds = 2;

Api g_api;
Manager* g_manager = nullptr;
ThermalManager* g_thermal = nullptr;
int64_t g_target_ns = 33'333'333;
// The system names how often it wants reports (a device may say 160 ms, far above a frame).
// Frames in between are folded into their longest, so a spike is never averaged away.
int64_t g_report_interval_ns = 0;
int64_t g_pending_max_ns = 0;
std::chrono::steady_clock::time_point g_last_report;
// The GPU side (OnGpuFrame): the longest frame since the last swap, taken by OnFrame and folded like the CPU
// side. g_work is the one report object, made at Start; null while the GPU time is not used.
std::atomic<int64_t> g_gpu_latest_ns{0};
int64_t g_pending_gpu_max_ns = 0;
WorkDuration* g_work = nullptr;

std::mutex g_mutex;  // guards the session, the thread table and the counters below
Session* g_session = nullptr;
struct Tracked {
  int32_t tid = 0;
  int fd = -1;            // /proc/self/task/<tid>/schedstat, kept open
  uint64_t last_run = 0;  // on-CPU nanoseconds at the previous frame
};
std::vector<Tracked> g_threads;
std::chrono::steady_clock::time_point g_last_frame;

// Frames and their work since the last log line.
uint64_t g_frames = 0, g_work_sum = 0, g_work_max = 0, g_over = 0;
uint64_t g_gpu_frames = 0, g_gpu_sum = 0, g_gpu_max = 0;
uint64_t g_thread_changes = 0;  // thread sets moved into the session (setThreads) instead of a new session
// Sessions the system refused in a row; at kMaxCreateFailures ADPF gives up until the next Start.
constexpr int kMaxCreateFailures = 3;
int g_create_failures = 0;
std::atomic<bool> g_gave_up{false};

std::atomic<bool> g_started{false}, g_active{true}, g_stop{false};
std::thread g_thread;
std::mutex g_wake_mutex;
std::condition_variable g_wake;

uint64_t ReadRunNs(int fd) {
  if (fd < 0) return 0;
  char text[96];
  const ssize_t n = pread(fd, text, sizeof(text) - 1, 0);
  if (n <= 0) return 0;
  text[n] = 0;
  return std::strtoull(text, nullptr, 10);  // first field: time on a CPU, ns
}

void CloseThreads() {
  for (Tracked& t : g_threads) {
    if (t.fd >= 0) close(t.fd);
  }
  g_threads.clear();
}

void CloseSessionLocked() {
  if (g_session && g_api.close_session) g_api.close_session(g_session);
  g_session = nullptr;
  CloseThreads();
}

// The threads that did the most work over the last window, busiest first. The audio and
// system threads are left out: they have their own priorities and a hint would only
// raise clocks for work that is not the frame.
struct Candidate {
  int32_t tid;
  uint64_t run_ns;
};
std::vector<Candidate> ScanThreads() {
  std::vector<Candidate> found;
  DIR* dir = opendir("/proc/self/task");
  if (!dir) return found;
  while (const dirent* entry = readdir(dir)) {
    const int32_t tid = std::atoi(entry->d_name);
    if (tid <= 0) continue;
    char path[64];
    std::snprintf(path, sizeof(path), "/proc/self/task/%d/schedstat", tid);
    const int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) continue;
    found.push_back({tid, ReadRunNs(fd)});
    close(fd);
  }
  closedir(dir);
  return found;
}

bool IgnoredThread(int32_t tid) {
  char path[64], name[32] = {};
  std::snprintf(path, sizeof(path), "/proc/self/task/%d/comm", tid);
  const int fd = open(path, O_RDONLY | O_CLOEXEC);
  if (fd < 0) return true;
  const ssize_t n = read(fd, name, sizeof(name) - 1);
  close(fd);
  if (n <= 0) return true;
  const std::string comm(name);
  for (const char* skip : {"Audio", "AAudio", "XMA", "SDL", "binder", "Signal", "HeapTask", "FinalizerD",
                           "ReferenceQ", "Jit thread", "renut-adpf", "RenderThread", "hwuiTask", "mali-", "kgsl"}) {
    if (comm.find(skip) != std::string::npos) return true;
  }
  return false;
}

// Follows these threads' on-CPU time from now on, in place of the ones before. Requires g_mutex.
void TrackThreads(const std::vector<int32_t>& ids) {
  CloseThreads();
  for (const int32_t tid : ids) {
    Tracked t;
    t.tid = tid;
    char path[64];
    std::snprintf(path, sizeof(path), "/proc/self/task/%d/schedstat", tid);
    t.fd = open(path, O_RDONLY | O_CLOEXEC);
    t.last_run = ReadRunNs(t.fd);
    g_threads.push_back(t);
  }
}

// Makes a session over the threads that were busiest in the last window, replacing the old one.
void BuildSession(const std::vector<Candidate>& before, const std::vector<Candidate>& after, double seconds) {
  if (!g_manager || !g_api.create_session) return;
  std::vector<Candidate> busy;
  for (const Candidate& now : after) {
    uint64_t was = 0;
    for (const Candidate& old : before) {
      if (old.tid == now.tid) { was = old.run_ns; break; }
    }
    const uint64_t used = now.run_ns > was ? now.run_ns - was : 0;
    if (double(used) / 1e9 / seconds >= kBusyShare && !IgnoredThread(now.tid)) busy.push_back({now.tid, used});
  }
  std::sort(busy.begin(), busy.end(), [](const Candidate& a, const Candidate& b) { return a.run_ns > b.run_ns; });
  if (busy.size() > kMaxThreads) busy.resize(kMaxThreads);
  if (busy.empty()) return;

  std::vector<int32_t> ids;
  for (const Candidate& c : busy) ids.push_back(c.tid);
  std::lock_guard<std::mutex> lock(g_mutex);
  // Unchanged: keep the session (and its history in the system's governor).
  if (g_session && g_threads.size() == ids.size()) {
    bool same = true;
    for (size_t i = 0; i < ids.size(); ++i) {
      if (std::find_if(g_threads.begin(), g_threads.end(), [&](const Tracked& t) { return t.tid == ids[i]; }) ==
          g_threads.end()) {
        same = false;
        break;
      }
    }
    if (same) return;
  }
  // Another set: the session keeps going over the new threads where the system can move it (API 34), so the
  // governor keeps what it learned of the game's frames. A new session starts that over, and the busiest
  // threads trade places often enough (the last of six, every few seconds) that it never got far.
  if (g_session && g_api.set_threads && g_api.set_threads(g_session, ids.data(), ids.size()) == 0) {
    TrackThreads(ids);
    ++g_thread_changes;
    return;
  }
  CloseSessionLocked();
  Session* session = g_api.create_session(g_manager, ids.data(), ids.size(), g_target_ns);
  if (!session) {
    // A device that turns every session down would be asked again every round: after a few in a row,
    // ADPF stops trying until the next start.
    if (++g_create_failures >= kMaxCreateFailures) {
      g_gave_up = true;
      REXLOG_CAT_WARN(rex::log::renut, "Renut: ADPF: {} hint sessions in a row were refused; ADPF stays off",
                      g_create_failures);
    } else {
      REXLOG_CAT_WARN(rex::log::renut, "Renut: ADPF could not create a hint session for {} threads", ids.size());
    }
    return;
  }
  g_create_failures = 0;
  g_session = session;
  TrackThreads(ids);
  g_last_frame = std::chrono::steady_clock::time_point{};
  std::string list;
  for (const int32_t tid : ids) list += (list.empty() ? "" : ",") + std::to_string(tid);
  REXLOG_CAT_INFO(rex::log::renut, "Renut: ADPF hint session over {} threads [{}], target {:.1f} ms per frame", ids.size(), list,
              double(g_target_ns) / 1e6);
}

void Maintain() {
  pthread_setname_np(pthread_self(), "renut-adpf");
  setpriority(PRIO_PROCESS, 0, 10);  // behind the game
  std::vector<Candidate> before = ScanThreads();
  auto scanned = std::chrono::steady_clock::now();
  auto last_log = scanned;
  int log_round = 0;
  while (!g_stop.load()) {
    {
      std::unique_lock<std::mutex> lock(g_wake_mutex);
      g_wake.wait_for(lock, std::chrono::seconds(kScanSeconds), [] { return g_stop.load(); });
    }
    if (g_stop.load()) break;
    if (g_gave_up.load()) continue;  // the system refuses sessions: nothing to scan or log
    const auto now = std::chrono::steady_clock::now();
    const double seconds = std::chrono::duration<double>(now - scanned).count();
    std::vector<Candidate> after = ScanThreads();
    scanned = now;
    // Re-pick the set every round while the game runs; a paused game has none worth hinting.
    if (renut::GetSettings().adpf.Get() && g_active.load() && seconds > 0.5) {
      BuildSession(before, after, seconds);
    } else {
      std::lock_guard<std::mutex> lock(g_mutex);
      CloseSessionLocked();
    }
    before = std::move(after);

    if (now - last_log >= std::chrono::seconds(10)) {
      last_log = now;
      uint64_t frames, mean_us, max_us, over, gpu_frames, gpu_mean_us, gpu_max_us;
      bool gpu_reported;
      uint64_t thread_changes;
      {
        std::lock_guard<std::mutex> lock(g_mutex);
        frames = g_frames;
        mean_us = frames ? g_work_sum / frames / 1000 : 0;
        max_us = g_work_max / 1000;
        over = g_over;
        gpu_frames = g_gpu_frames;
        gpu_mean_us = gpu_frames ? g_gpu_sum / gpu_frames / 1000 : 0;
        gpu_max_us = g_gpu_max / 1000;
        g_frames = g_work_sum = g_work_max = g_over = 0;
        g_gpu_frames = g_gpu_sum = g_gpu_max = 0;
        gpu_reported = g_work != nullptr;
        thread_changes = g_thread_changes;
        g_thread_changes = 0;
      }
      float headroom = -1.0f;
      if (g_thermal && g_api.thermal_headroom) headroom = g_api.thermal_headroom(g_thermal, 10);
      ++log_round;
      REXLOG_CAT_INFO(rex::log::renut, 
          "Renut: ADPF {} frames in 10 s, work mean {:.1f} ms max {:.1f} ms of {:.1f} ms, {} over the target; "
          "GPU mean {:.1f} ms max {:.1f} ms over {} frames{}; thermal headroom {:.2f}; {} thread changes kept "
          "in the session",
          frames, mean_us / 1000.0, max_us / 1000.0, double(g_target_ns) / 1e6, over, gpu_mean_us / 1000.0,
          gpu_max_us / 1000.0, gpu_frames, gpu_reported ? "" : " (not reported)", headroom, thread_changes);
    }
  }
}

}  // namespace

namespace {
// The time a frame has at that rate. Unlimited has no deadline; the work is judged
// against the 120 Hz of the fastest panels, so the governor still aims for speed.
int64_t FramePeriodNs(int fps) { return int64_t(1e9 / double(fps > 0 ? fps : 120)); }
}  // namespace

void SetTargetFps(int fps) {
  const int64_t period = FramePeriodNs(fps);
  std::lock_guard<std::mutex> lock(g_mutex);
  g_target_ns = period;
  if (g_session && g_api.update_target) g_api.update_target(g_session, period);
}

void Start() {
  if (g_started.exchange(true)) return;
  const int target = renut::pacing::Target();
  const double target_fps = target > 0 ? double(target) : 120.0;
  if (!renut::GetSettings().adpf.Get()) {
    REXLOG_CAT_INFO(rex::log::renut, "Renut: ADPF off (renut_adpf = false)");
    g_started = false;
    return;
  }
  void* lib = dlopen("libandroid.so", RTLD_NOW);
  auto sym = [&](const char* name) { return lib ? dlsym(lib, name) : nullptr; };
  g_api.get_manager = reinterpret_cast<decltype(g_api.get_manager)>(sym("APerformanceHint_getManager"));
  g_api.create_session = reinterpret_cast<decltype(g_api.create_session)>(sym("APerformanceHint_createSession"));
  g_api.preferred_rate =
      reinterpret_cast<decltype(g_api.preferred_rate)>(sym("APerformanceHint_getPreferredUpdateRateNanos"));
  g_api.update_target =
      reinterpret_cast<decltype(g_api.update_target)>(sym("APerformanceHint_updateTargetWorkDuration"));
  g_api.report_actual =
      reinterpret_cast<decltype(g_api.report_actual)>(sym("APerformanceHint_reportActualWorkDuration"));
  g_api.close_session = reinterpret_cast<decltype(g_api.close_session)>(sym("APerformanceHint_closeSession"));
  g_api.set_threads = reinterpret_cast<decltype(g_api.set_threads)>(sym("APerformanceHint_setThreads"));
  g_api.work_create = reinterpret_cast<decltype(g_api.work_create)>(sym("AWorkDuration_create"));
  g_api.work_release = reinterpret_cast<decltype(g_api.work_release)>(sym("AWorkDuration_release"));
  g_api.work_set_start =
      reinterpret_cast<decltype(g_api.work_set_start)>(sym("AWorkDuration_setWorkPeriodStartTimestampNanos"));
  g_api.work_set_total =
      reinterpret_cast<decltype(g_api.work_set_total)>(sym("AWorkDuration_setActualTotalDurationNanos"));
  g_api.work_set_cpu = reinterpret_cast<decltype(g_api.work_set_cpu)>(sym("AWorkDuration_setActualCpuDurationNanos"));
  g_api.work_set_gpu = reinterpret_cast<decltype(g_api.work_set_gpu)>(sym("AWorkDuration_setActualGpuDurationNanos"));
  g_api.report_work =
      reinterpret_cast<decltype(g_api.report_work)>(sym("APerformanceHint_reportActualWorkDuration2"));
  g_api.thermal_acquire = reinterpret_cast<decltype(g_api.thermal_acquire)>(sym("AThermal_acquireManager"));
  g_api.thermal_headroom =
      reinterpret_cast<decltype(g_api.thermal_headroom)>(sym("AThermal_getThermalHeadroom"));
  if (!g_api.get_manager || !g_api.create_session || !g_api.report_actual || !g_api.close_session) {
    REXLOG_CAT_INFO(rex::log::renut, "Renut: ADPF is not available on this Android version (needs API 33)");
    g_started = false;
    return;
  }
  g_manager = g_api.get_manager();
  if (!g_manager) {
    REXLOG_CAT_INFO(rex::log::renut, "Renut: ADPF: the device has no performance hint manager");
    g_started = false;
    return;
  }
  // A negative update rate is the system saying it has no hint sessions (the Galaxy Tab A9+ on Android 15
  // answers -1): every session would fail.
  const int64_t rate = g_api.preferred_rate ? g_api.preferred_rate(g_manager) : 0;
  if (rate < 0) {
    REXLOG_CAT_INFO(rex::log::renut, "Renut: ADPF: this device offers no hint sessions (preferred update rate {}); "
                    "ADPF stays off", rate);
    g_started = false;
    return;
  }
  if (g_api.thermal_acquire) g_thermal = g_api.thermal_acquire();
  const bool work_api = g_api.work_create && g_api.work_release && g_api.work_set_start && g_api.work_set_total &&
                        g_api.work_set_cpu && g_api.work_set_gpu && g_api.report_work;
  if (renut::GetSettings().adpf_gpu_time.Get() && work_api) g_work = g_api.work_create();
  REXLOG_CAT_INFO(rex::log::renut, "Renut: ADPF GPU time: {}",
                  g_work                                         ? "reported with each frame"
                  : !renut::GetSettings().adpf_gpu_time.Get() ? "off (renut_adpf_gpu_time = false)"
                                                                 : "not reported (needs API 35)");
  g_target_ns = int64_t(1e9 / std::max(1.0, target_fps));
  // Never slower than a few frames: the governor needs to see a load change quickly.
  g_report_interval_ns = rate > 0 ? std::min<int64_t>(rate, 100'000'000) : 0;
  REXLOG_CAT_INFO(rex::log::renut, "Renut: ADPF available: target {:.1f} ms ({:.0f} FPS), preferred update interval {:.1f} ms, thermal {}",
              double(g_target_ns) / 1e6, target_fps, double(rate) / 1e6, g_thermal ? "yes" : "no");
  g_stop = false;
  g_gave_up = false;
  g_create_failures = 0;
  renut_frame_hook = &OnFrame;
  g_thread = std::thread(Maintain);
}

void Stop() {
  if (!g_started.exchange(false)) return;
  renut_frame_hook = nullptr;
  g_stop = true;
  g_wake.notify_all();
  if (g_thread.joinable()) g_thread.join();
  std::lock_guard<std::mutex> lock(g_mutex);
  CloseSessionLocked();
  if (g_work) g_api.work_release(g_work);
  g_work = nullptr;
}

void SetActive(bool active) {
  g_active = active;
  if (!active) {
    std::lock_guard<std::mutex> lock(g_mutex);
    CloseSessionLocked();
  }
  g_wake.notify_all();
}

void OnFrame() {
  if (!g_active.load(std::memory_order_relaxed)) return;
  std::unique_lock<std::mutex> lock(g_mutex, std::try_to_lock);
  if (!lock.owns_lock() || !g_session || g_threads.empty()) return;  // never wait in the swap path
  const auto now = std::chrono::steady_clock::now();
  // The longest any thread worked since the last frame is the frame's critical path.
  uint64_t longest = 0;
  for (Tracked& t : g_threads) {
    const uint64_t run = ReadRunNs(t.fd);
    if (run > t.last_run) longest = std::max(longest, run - t.last_run);
    t.last_run = run;
  }
  const bool first = g_last_frame == std::chrono::steady_clock::time_point{};
  const int64_t wall = first ? 0 : std::chrono::duration_cast<std::chrono::nanoseconds>(now - g_last_frame).count();
  g_last_frame = now;
  // Not a frame's work: the first after a (re)start, or a gap (a load, a pause).
  if (first || wall <= 0 || wall > 250'000'000) return;
  const int64_t actual = std::min<int64_t>(std::max<int64_t>(int64_t(longest), 500'000), wall);
  g_pending_max_ns = std::max(g_pending_max_ns, actual);
  // The GPU time of the latest frame whose fence signalled (a frame or two behind this one).
  const int64_t gpu = std::min<int64_t>(g_gpu_latest_ns.exchange(0, std::memory_order_relaxed), 250'000'000);
  if (gpu > 0) {
    g_pending_gpu_max_ns = std::max(g_pending_gpu_max_ns, gpu);
    ++g_gpu_frames;
    g_gpu_sum += uint64_t(gpu);
    g_gpu_max = std::max<uint64_t>(g_gpu_max, uint64_t(gpu));
  }
  if (g_report_interval_ns <= 0 || now - g_last_report >= std::chrono::nanoseconds(g_report_interval_ns)) {
    bool reported = false;
    if (g_work && g_pending_gpu_max_ns > 0) {
      // The frame's work is as long as its longer part: the CPU and the GPU run one after the other's frame.
      const int64_t total = std::max(g_pending_max_ns, g_pending_gpu_max_ns);
      const int64_t now_ns =
          std::chrono::duration_cast<std::chrono::nanoseconds>(now.time_since_epoch()).count();
      g_api.work_set_start(g_work, std::max<int64_t>(now_ns - total, 1));
      g_api.work_set_total(g_work, total);
      g_api.work_set_cpu(g_work, g_pending_max_ns);
      g_api.work_set_gpu(g_work, g_pending_gpu_max_ns);
      reported = g_api.report_work(g_session, g_work) == 0;
      if (!reported) {
        // Refused (a vendor build without the GPU part): the CPU time alone from now on.
        REXLOG_CAT_WARN(rex::log::renut, "Renut: ADPF refused a report with the GPU time; the CPU time only from now on");
        g_api.work_release(g_work);
        g_work = nullptr;
      }
    }
    if (!reported) g_api.report_actual(g_session, g_pending_max_ns);
    g_pending_max_ns = 0;
    g_pending_gpu_max_ns = 0;
    g_last_report = now;
  }
  ++g_frames;
  g_work_sum += uint64_t(actual);
  g_work_max = std::max<uint64_t>(g_work_max, uint64_t(actual));
  if (actual > g_target_ns) ++g_over;
}

void OnGpuFrame(int64_t ns) {
  // Two frames may finish between swaps: the longer one is kept, as the CPU side keeps its longest.
  int64_t seen = g_gpu_latest_ns.load(std::memory_order_relaxed);
  while (ns > seen && !g_gpu_latest_ns.compare_exchange_weak(seen, ns, std::memory_order_relaxed)) {
  }
}

}  // namespace renut::adpf
