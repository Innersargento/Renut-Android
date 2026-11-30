// Which cores the game's threads run on (see thread_placement.h).
#include "platform/thread_placement.h"

#include <dirent.h>
#include <fcntl.h>
#include <pthread.h>
#include <sys/resource.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_set>

#include "platform/log.h"

namespace renut::cores {

namespace {
// One number per core from /sys/devices/system/cpu/cpu<N>/<file>; the count of cores read, 0 if any is missing.
int ReadPerCore(const char* file, unsigned (&values)[64]) {
  int cores = 0;
  for (int cpu = 0; cpu < 64; ++cpu) {
    char path[96];
    std::snprintf(path, sizeof path, "/sys/devices/system/cpu/cpu%d/%s", cpu, file);
    FILE* stream = std::fopen(path, "r");
    if (!stream) break;
    const bool read = std::fscanf(stream, "%u", &values[cpu]) == 1;
    std::fclose(stream);
    if (!read) return 0;
    cores = cpu + 1;
  }
  return cores;
}
}  // namespace

const FastCores& Fast() {
  static const FastCores fast = [] {
    FastCores result;
    CPU_ZERO(&result.set);
    // The scheduler's own measure of each core (1024 = the fastest), which counts the core's design and not only
    // its clock: the Tab A9+'s A55 at 1.8 GHz are 439 next to its A78 at 2.2 GHz, though their clocks are 82%
    // apart. The top clock where the kernel has no capacities.
    unsigned top[64] = {};
    result.cores = ReadPerCore("cpu_capacity", top);
    if (!result.cores) result.cores = ReadPerCore("cpufreq/cpuinfo_max_freq", top);
    unsigned fastest = 0;
    for (int cpu = 0; cpu < result.cores; ++cpu) fastest = std::max(fastest, top[cpu]);
    if (!fastest) return result;
    for (int cpu = 0; cpu < result.cores; ++cpu) {
      if (uint64_t(top[cpu]) * 10 >= uint64_t(fastest) * 7) {
        CPU_SET(cpu, &result.set);
        ++result.chosen;
      }
    }
    if (result.chosen < 2 || result.chosen == result.cores) result.chosen = 0;
    return result;
  }();
  return fast;
}

namespace {

constexpr int kMaxFastCores = 3;
constexpr int kMinSlowCores = 2;
constexpr auto kScanInterval = std::chrono::seconds(2);
// The audio threads are raised to -10 (audio_threads.cpp) and keep the fast cores.
constexpr int kRaisedNice = -10;

cpu_set_t g_slow;
std::thread g_thread;
std::mutex g_mutex;
std::condition_variable g_wake;
bool g_stop = false;  // guarded by g_mutex

std::string CoreList(const cpu_set_t& set, int cores) {
  std::string list;
  for (int cpu = 0; cpu < cores; ++cpu) {
    if (CPU_ISSET(cpu, &set)) list += (list.empty() ? "" : ",") + std::to_string(cpu);
  }
  return list;
}

bool ReadComm(pid_t tid, char (&name)[32]) {
  char path[64];
  std::snprintf(path, sizeof path, "/proc/self/task/%d/comm", tid);
  const int fd = open(path, O_RDONLY | O_CLOEXEC);
  if (fd < 0) return false;
  const ssize_t n = read(fd, name, sizeof(name) - 1);
  close(fd);
  if (n <= 0) return false;
  name[n] = 0;
  if (char* end = std::strchr(name, '\n')) *end = 0;
  return true;
}

// The game's worker threads not seen before go to the slower cores. A thread is looked at once: one raised later
// (the audio mixer raises itself at its entry) sets its own cores after this, and that stands.
void PlaceNew(std::unordered_set<pid_t>& seen) {
  DIR* dir = opendir("/proc/self/task");
  if (!dir) return;
  while (const dirent* entry = readdir(dir)) {
    const pid_t tid = pid_t(std::atoi(entry->d_name));
    if (tid <= 0 || !seen.insert(tid).second) continue;
    char name[32] = {};
    if (!ReadComm(tid, name)) continue;
    // The SDK names the guest's threads XThread<object>; the main one is "Main XThread".
    if (std::strncmp(name, "XThread", 7) != 0) continue;
    errno = 0;
    const int nice = getpriority(PRIO_PROCESS, id_t(tid));
    if (errno == 0 && nice <= kRaisedNice) continue;
    if (sched_setaffinity(tid, sizeof g_slow, &g_slow) == 0) {
      REXLOG_CAT_INFO(rex::log::renut, "Renut: thread placement: '{}' (tid {}) on the slower cores", name, tid);
    } else {
      REXLOG_CAT_WARN(rex::log::renut, "Renut: thread placement: '{}' (tid {}) could not be moved: errno {}", name,
                      tid, errno);
    }
  }
  closedir(dir);
}

void Run() {
  pthread_setname_np(pthread_self(), "renut-place");
  setpriority(PRIO_PROCESS, 0, 10);  // behind the game
  std::unordered_set<pid_t> seen;
  std::unique_lock<std::mutex> lock(g_mutex);
  while (!g_stop) {
    lock.unlock();
    PlaceNew(seen);
    lock.lock();
    g_wake.wait_for(lock, kScanInterval, [] { return g_stop; });
  }
}

}  // namespace

void Start() {
  if (g_thread.joinable()) return;
  const FastCores& fast = Fast();
  const int slow = fast.chosen ? fast.cores - fast.chosen : 0;
  if (!fast.chosen || fast.chosen > kMaxFastCores || slow < kMinSlowCores) {
    REXLOG_CAT_INFO(rex::log::renut,
                    "Renut: thread placement not needed: {} fast cores of {} (only with at most {} fast and at least "
                    "{} slower)",
                    fast.chosen, fast.cores, kMaxFastCores, kMinSlowCores);
    return;
  }
  CPU_ZERO(&g_slow);
  for (int cpu = 0; cpu < fast.cores; ++cpu) {
    if (!CPU_ISSET(cpu, &fast.set)) CPU_SET(cpu, &g_slow);
  }
  REXLOG_CAT_INFO(rex::log::renut,
                  "Renut: thread placement: the game's worker threads on cores {}, cores {} left to the main thread, "
                  "the GPU backend, the recorder and the audio",
                  CoreList(g_slow, fast.cores), CoreList(fast.set, fast.cores));
  {
    std::lock_guard<std::mutex> lock(g_mutex);
    g_stop = false;
  }
  g_thread = std::thread(Run);
}

void Stop() {
  if (!g_thread.joinable()) return;
  {
    std::lock_guard<std::mutex> lock(g_mutex);
    g_stop = true;
  }
  g_wake.notify_all();
  g_thread.join();
}

}  // namespace renut::cores
