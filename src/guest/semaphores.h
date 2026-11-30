#pragma once
// The game's semaphores, kept in reNut's own code (semaphores.cpp).
//
// Every semaphore the title makes is Havok's (its one CreateSemaphore, sub_82BCD478, is called only from the
// physics engine): the job queue's, which wake the physics workers for each batch of jobs. The SDK's semaphore
// wakes every thread waiting on it at each release, and again each time one of them takes a unit, so a job for
// one worker woke them all and all but one went back to sleep. Here the game's unnamed semaphores live in the
// app: a release wakes as many waiters as it lets in, taking a unit wakes nobody, and nothing enters the kernel
// when nobody sleeps. The SDK still makes the object, so the handle stays valid for everything else; its count is
// simply never used.
#include <cstdint>

struct PPCContext;

namespace renut::semaphores {

// NtWaitForSingleObjectEx(handle, mode, alertable, timeout) on one of these semaphores: waits for it and returns
// true with the status in r3. False when the handle is not one of them, for the SDK to wait on.
bool Wait(PPCContext& ctx, uint8_t* base);

}  // namespace renut::semaphores
