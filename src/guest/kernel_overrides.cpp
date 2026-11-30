// Replacements for the SDK's kernel exports that reNut needs to behave
// differently. The SDK is used exactly as released: the recompiled game calls
// an import by a symbol name (`__imp__<Export>`), and the build compiles the
// game's code with that name replaced by `renut_imp_<Export>` for each export
// listed in kernel_overrides.h. What is defined here is therefore what the
// game calls; the SDK's own function stays reachable under its real name for
// whatever the override does not take over.
#include <cstdint>
#include "platform/guest.h"
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <mutex>
#include <thread>
#include <vector>

#include <rex/ppc/context.h>
#include <rex/ppc/recompiled_code.h>
#include <rex/ppc/hook.h>
#include <rex/chrono.h>

#include "guest_address.h"
#include "platform/audio_threads.h"
#include "platform/log.h"
#include "host_support.h"
#include "semaphores.h"

#define X(name) extern "C" void __imp__##name(PPCContext& __restrict ctx, uint8_t* base);
#include "kernel_overrides.h"
#undef X

// XAudioRegisterRenderDriverClient(callback, driver*) and XAudioUnregisterRenderDriverClient(driver). On the
// console, unregistering does not return while the client's callback is running, and Banjo relies on it: its
// audio engine's destructor (IDB 0x82666C80) unregisters the client, then sets the engine event 0x82FA7C3C once
// and waits for its mixer leader thread (sub_82664508) to end. The callback (sub_82664B70) stores its thread at
// engine+0x12C while it runs, sets that same event to ask the leader for a frame, and clears 0x12C before it
// returns; the leader ends only when it wakes and finds 0x12C clear. The SDK's unregister returns at once, so a
// callback still running took the destructor's wake-up for a frame request: the leader went back to waiting and
// the destructor waited for it for ever (the first 3D scene, or the next load, froze with the sound cut). (The
// leftover signal the next engine's leader would trip on is game_fixes.cpp's, at sub_82664680.)
//
// The callback is counted while it runs. Unregistering first marks the client closing, so a callback the SDK's
// worker had already picked up before the unregister returns without running the title's code, then waits for
// the one running to finish. Banjo has one render client.
namespace {
std::mutex g_render_mutex;
std::condition_variable g_render_done;
std::atomic<int> g_render_running{0};
std::atomic<bool> g_render_closing{false};
thread_local bool t_in_render_callback = false;
}  // namespace

extern "C" void renut_imp_XAudioRegisterRenderDriverClient(PPCContext& __restrict ctx, uint8_t* base) {
  g_render_closing.store(false);
  __imp__XAudioRegisterRenderDriverClient(ctx, base);
}

extern "C" void renut_imp_XAudioUnregisterRenderDriverClient(PPCContext& __restrict ctx, uint8_t* base) {
  g_render_closing.store(true);
  __imp__XAudioUnregisterRenderDriverClient(ctx, base);
  if (t_in_render_callback) return;  // from inside the callback itself: it cannot wait for itself
  std::unique_lock lock(g_render_mutex);
  // Bounded, as the old audio output was, in case the caller holds something the callback is blocked on.
  if (!g_render_done.wait_for(lock, std::chrono::seconds(1), [] { return g_render_running.load() == 0; }))
    REXLOG_CAT_WARN(rex::log::renut, "Renut: the audio render callback was still running 1 s after its client was unregistered");
}

// The title's audio render callback (registered by its audio engine; IDB 0x82667770).
extern "C" void __imp__sub_82664B70(PPCContext& __restrict, uint8_t*);
REX_HOOK_RAW(sub_82664B70) {
  renut::audio::OnRenderCallback();
  g_render_running.fetch_add(1);
  if (!g_render_closing.load()) {
    t_in_render_callback = true;
    __imp__sub_82664B70(ctx, base);
    t_in_render_callback = false;
  }
  if (g_render_running.fetch_sub(1) == 1) {
    std::lock_guard lock(g_render_mutex);
    g_render_done.notify_all();
  }
}

// The player's pause (host_support.h): a guest thread parks here, at the point
// where it would have waited, delayed or yielded anyway, and carries on into
// the SDK's own function when the pause is released. Parking a thread anywhere
// else could leave it holding the allocator or a kernel lock that the threads
// still running need.
#define RENUT_PAUSE_POINT(name)                                                 \
  extern "C" void renut_imp_##name(PPCContext& __restrict ctx, uint8_t* base) { \
    renut::WaitIfTitlePaused();                                                 \
    __imp__##name(ctx, base);                                                   \
  }
RENUT_PAUSE_POINT(KeDelayExecutionThread)
RENUT_PAUSE_POINT(NtYieldExecution)
RENUT_PAUSE_POINT(KeWaitForSingleObject)
RENUT_PAUSE_POINT(KeWaitForMultipleObjects)
RENUT_PAUSE_POINT(NtWaitForMultipleObjectsEx)
RENUT_PAUSE_POINT(NtSignalAndWaitForSingleObjectEx)
#undef RENUT_PAUSE_POINT

// A pause point too, and the game's own semaphores are waited on in reNut's code (semaphores.h).
extern "C" void renut_imp_NtWaitForSingleObjectEx(PPCContext& __restrict ctx, uint8_t* base) {
  renut::WaitIfTitlePaused();
  if (renut::semaphores::Wait(ctx, base)) return;
  __imp__NtWaitForSingleObjectEx(ctx, base);
}
