// Which cores the game's threads run on.
//
// Phones with two fast cores (the Galaxy Tab A9+ and A14: two big cores and six little ones) had every busy
// thread on the two big cores: the system's scheduler moves a thread that keeps a core busy to a big core, and the
// game keeps about eight of them busy (its main thread, the GPU backend, the recorder, two physics workers, two
// render job workers, the audio mixer). Measured on the Tab A9+ in Nutty Acres: ~4.4 cores of work on 2 big cores,
// the main thread preempted ~1 200 times a second, the six little cores mostly idle.
//
// So, on such phones, the game's own worker threads (the guest threads the SDK names XThread..., whose jobs run
// beside the frame's critical path) are kept on the slower cores. The fast cores are left to the threads that
// carry the frame, which stay free to use any core. The audio threads keep their own placement
// (platform/audio_threads.h): a thread raised to nice -10 or above is never moved.
#pragma once

#include <sched.h>

namespace renut::cores {

// The cores within 70% of the fastest by the scheduler's capacity (cpu_capacity; the top clock where there is
// none): the big and prime cores. `chosen` is 0 when that is every core or fewer than two (nothing to tell apart).
// Read once.
struct FastCores {
  cpu_set_t set;
  int chosen = 0, cores = 0;
};
const FastCores& Fast();

// Starts the thread that places the game's worker threads, if the phone has at most three fast cores and at least
// two slower ones. At the title's launch.
void Start();
// Stops it. Before the runtime is torn down.
void Stop();

}  // namespace renut::cores
