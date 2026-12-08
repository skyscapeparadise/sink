#pragma once

#include <chrono>

// The clock sinkdemo and sinksing keep time by. Normally it's the real clock.
// For frame capture (SINK_CAPTURE_DEMO, see main.cpp) it's a simulated one
// that moves only when a frame is drawn, by one frame's length, so the demo
// comes out at its real pace however long each captured frame takes to save.
//
// While simulated, the demo's thread lives by event time: when it wakes from
// a sleep, the time is the moment it asked to wake at, not the frame's. Each
// frame lets it run through everything due by that frame's time before the
// frame is drawn (advance_to), so frame N shows exactly what the real demo
// would show N frames in.
namespace demo_clock {

using Clock = std::chrono::steady_clock;
using TimePoint = Clock::time_point;

TimePoint now();
void sleep_until(TimePoint t);
inline void sleep_for(Clock::duration d) { sleep_until(now() + d); }

// Capture only, from the main thread. start_simulated() switches to the
// simulated clock at time zero. expect_thread() is called before starting
// the demo's thread, which calls join() first thing and leave() last; until
// it leaves, every advance_to() waits for it.
void start_simulated();
void expect_thread();
void join();
void leave();
// Moves simulated time to `t` since start_simulated() and returns once the
// demo's thread is asleep past it, or has left.
void advance_to(Clock::duration t);
// Whether a thread expected by expect_thread() has left.
bool thread_done();
// Back to the real clock, waking the demo's thread: quitting mid-capture
// joins that thread, which would otherwise wait for a frame forever.
void stop();

}  // namespace demo_clock
