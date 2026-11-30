// The game's semaphores, kept in reNut's own code (see semaphores.h).
//
// Four kernel exports are taken over (kernel_overrides.h): NtCreateSemaphore registers each unnamed semaphore the
// game makes, NtReleaseSemaphore and NtWaitForSingleObjectEx serve the registered ones here, and NtClose forgets one
// before the SDK closes its handle. The game reaches its semaphores through nothing else: it does not import
// NtWaitForMultipleObjectsEx, and its ObReferenceObjectByHandle calls are on thread handles (priority, affinity).
#include "guest/semaphores.h"

#include <linux/futex.h>
#include <sys/syscall.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <ctime>

#include <rex/kernel/object/kernel_thread.h>
#include <rex/ppc/context.h>

#include "guest/guest_address.h"
#include "platform/log.h"

#define X(name) extern "C" void __imp__##name(PPCContext& __restrict ctx, uint8_t* base);
X(NtCreateSemaphore)
X(NtReleaseSemaphore)
X(NtClose)
#undef X

namespace renut::semaphores {
namespace {

constexpr uint32_t kStatusSuccess = 0, kStatusTimeout = 0x102, kStatusLimitExceeded = 0xC0000047;
// A sleeping waiter looks for a stop request (the title closing) this often.
constexpr auto kStopCheck = std::chrono::milliseconds(100);
// Havok makes six; more are left to the SDK.
constexpr size_t kSlots = 32;
// Marks a slot being filled: not a handle (kernel handles are multiples of 4) and not a pseudo handle (-1, -2).
constexpr uint32_t kClaimed = 1;

uint32_t LoadBE32(const uint8_t* p) {
  return uint32_t(p[0]) << 24 | uint32_t(p[1]) << 16 | uint32_t(p[2]) << 8 | uint32_t(p[3]);
}
void StoreBE32(uint8_t* p, uint32_t v) {
  p[0] = uint8_t(v >> 24), p[1] = uint8_t(v >> 16), p[2] = uint8_t(v >> 8), p[3] = uint8_t(v);
}

long Futex(std::atomic<int32_t>* word, int op, int32_t value, const timespec* timeout) {
  return syscall(SYS_futex, reinterpret_cast<int32_t*>(word), op | FUTEX_PRIVATE_FLAG, value, timeout, nullptr, 0);
}

struct Semaphore {
  // 0 when the slot is free. A slot is taken again only once nobody waits on it (`waiters`), so a thread still
  // inside Wait on a closed handle never sees its semaphore reused under it.
  std::atomic<uint32_t> handle{0};
  std::atomic<int32_t> count{0};
  std::atomic<int32_t> waiters{0};
  int32_t limit = 0;

  bool TryTake() {
    int32_t c = count.load(std::memory_order_relaxed);
    while (c > 0) {
      if (count.compare_exchange_weak(c, c - 1, std::memory_order_acquire, std::memory_order_relaxed)) return true;
    }
    return false;
  }

  // As many sleepers as units were let in, and nobody when nobody sleeps.
  bool Release(int32_t units, int32_t* previous) {
    int32_t c = count.load(std::memory_order_relaxed);
    do {
      if (units < 0 || units > limit - c) {
        *previous = c;
        return false;
      }
    } while (!count.compare_exchange_weak(c, c + units, std::memory_order_seq_cst, std::memory_order_relaxed));
    *previous = c;
    if (units > 0 && waiters.load(std::memory_order_seq_cst) > 0) Futex(&count, FUTEX_WAKE, units, nullptr);
    return true;
  }

  // True with a unit taken; false at the deadline. Throws rex::ThreadStop when the title stops.
  bool Take(std::chrono::steady_clock::time_point deadline, bool forever) {
    if (TryTake()) return true;
    if (!forever && std::chrono::steady_clock::now() >= deadline) return false;
    waiters.fetch_add(1, std::memory_order_seq_cst);
    // A waiter that leaves without a unit (timeout, stop) after a release meant for it hands the wake on.
    struct Leave {
      Semaphore& s;
      bool took = false;
      ~Leave() {
        s.waiters.fetch_sub(1, std::memory_order_seq_cst);
        if (!took && s.count.load(std::memory_order_seq_cst) > 0 && s.waiters.load(std::memory_order_seq_cst) > 0)
          Futex(&s.count, FUTEX_WAKE, 1, nullptr);
      }
    } leave{*this};
    while (true) {
      if (TryTake()) {
        leave.took = true;
        return true;
      }
      auto slice = kStopCheck;
      if (!forever) {
        const auto left = deadline - std::chrono::steady_clock::now();
        if (left <= std::chrono::steady_clock::duration::zero()) return false;
        if (left < slice) slice = std::chrono::duration_cast<std::chrono::milliseconds>(left) + std::chrono::milliseconds(1);
      }
      const timespec wait{time_t(slice.count() / 1000), long(slice.count() % 1000) * 1'000'000};
      Futex(&count, FUTEX_WAIT, 0, &wait);  // returns at once when count is no longer 0
      rex::kernel::KernelThread::CheckStop();
    }
  }
};

std::array<Semaphore, kSlots> g_slots;
std::atomic<bool> g_full_logged{false};

Semaphore* Find(uint32_t handle) {
  if (!handle) return nullptr;
  for (Semaphore& s : g_slots) {
    if (s.handle.load(std::memory_order_acquire) == handle) return &s;
  }
  return nullptr;
}

void Register(uint32_t handle, int32_t count, int32_t limit) {
  for (Semaphore& s : g_slots) {
    if (s.handle.load(std::memory_order_acquire) != 0 || s.waiters.load(std::memory_order_acquire) != 0) continue;
    uint32_t expected = 0;
    // Claimed, filled, then published under the real handle.
    if (!s.handle.compare_exchange_strong(expected, kClaimed, std::memory_order_acq_rel)) continue;
    s.count.store(count, std::memory_order_relaxed);
    s.limit = limit;
    s.handle.store(handle, std::memory_order_release);
    return;
  }
  if (!g_full_logged.exchange(true))
    REXLOG_CAT_WARN(rex::log::renut, "Renut: more than {} semaphores: the rest stay the SDK's", kSlots);
}

// The deadline of a kernel timeout (100 ns ticks: negative is relative, positive is a system time since 1601).
bool Deadline(uint8_t* base, uint32_t timeout_address, std::chrono::steady_clock::time_point* deadline) {
  const auto now = std::chrono::steady_clock::now();
  if (!timeout_address) return true;  // forever
  const uint8_t* p = GuestPtr(base, timeout_address);
  const int64_t ticks = int64_t(uint64_t(LoadBE32(p)) << 32 | LoadBE32(p + 4));
  std::chrono::nanoseconds wait;
  if (ticks <= 0) {
    wait = std::chrono::nanoseconds(-ticks * 100);
  } else {
    constexpr int64_t kUnixEpochTicks = 116444736000000000;  // 1601 to 1970
    const auto target = std::chrono::nanoseconds((ticks - kUnixEpochTicks) * 100);
    const auto system_now = std::chrono::system_clock::now().time_since_epoch();
    wait = std::max(std::chrono::nanoseconds::zero(),
                    std::chrono::duration_cast<std::chrono::nanoseconds>(target - system_now));
  }
  *deadline = now + wait;
  return false;
}

}  // namespace

bool Wait(PPCContext& ctx, uint8_t* base) {
  Semaphore* s = Find(ctx.r3.u32);
  if (!s) return false;
  // Alertable or not is the same here: the game's waits on its semaphores are not alertable (sub_82224908).
  std::chrono::steady_clock::time_point deadline;
  const bool forever = Deadline(base, ctx.r6.u32, &deadline);
  ctx.r3.u64 = s->Take(deadline, forever) ? kStatusSuccess : kStatusTimeout;
  return true;
}

}  // namespace renut::semaphores

using namespace renut::semaphores;

// NtCreateSemaphore(handle_out, attributes, count, limit). The SDK makes the object (the handle stays valid for
// NtClose and the rest); an unnamed one is then served here. A named one could be opened elsewhere: the SDK's.
extern "C" void renut_imp_NtCreateSemaphore(PPCContext& __restrict ctx, uint8_t* base) {
  const uint32_t handle_out = ctx.r3.u32, attributes = ctx.r4.u32;
  const int32_t count = ctx.r5.s32, limit = ctx.r6.s32;
  __imp__NtCreateSemaphore(ctx, base);
  if ((ctx.r3.u32 & 0x80000000u) || !handle_out || attributes) return;
  const uint32_t handle = LoadBE32(renut::GuestPtr(base, handle_out));
  if (handle) Register(handle, count, limit);
}

// NtReleaseSemaphore(handle, count, previous_out).
extern "C" void renut_imp_NtReleaseSemaphore(PPCContext& __restrict ctx, uint8_t* base) {
  Semaphore* s = Find(ctx.r3.u32);
  if (!s) return __imp__NtReleaseSemaphore(ctx, base);
  int32_t previous = 0;
  const bool released = s->Release(ctx.r4.s32, &previous);
  if (ctx.r5.u32) StoreBE32(renut::GuestPtr(base, ctx.r5.u32), uint32_t(previous));
  ctx.r3.u64 = released ? kStatusSuccess : kStatusLimitExceeded;
}

// NtClose(handle): a semaphore of ours is forgotten before the SDK frees the handle, which may then be reused.
extern "C" void renut_imp_NtClose(PPCContext& __restrict ctx, uint8_t* base) {
  if (Semaphore* s = Find(ctx.r3.u32)) s->handle.store(0, std::memory_order_release);
  __imp__NtClose(ctx, base);
}
