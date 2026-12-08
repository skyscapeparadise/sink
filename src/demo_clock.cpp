#include "demo_clock.hpp"

#include <condition_variable>
#include <iostream>
#include <mutex>
#include <thread>

namespace demo_clock {

namespace {

std::mutex g_mutex;
std::condition_variable g_wake;     // the demo's thread: time moved
std::condition_variable g_settled;  // advance_to: the demo's thread slept or left
bool g_simulated = false;
TimePoint g_epoch;
TimePoint g_frame_time;  // simulated time, as of the last advance_to
int g_threads = 0;       // expected and not yet left
bool g_was_expected = false;
bool g_sleeping = false;
TimePoint g_wake_at;

thread_local bool t_joined = false;
thread_local TimePoint t_now;  // a joined thread's event time

}  // namespace

TimePoint now() {
    std::lock_guard<std::mutex> lock(g_mutex);
    if (!g_simulated) return Clock::now();
    return t_joined ? t_now : g_frame_time;
}

void sleep_until(TimePoint t) {
    std::unique_lock<std::mutex> lock(g_mutex);
    if (!g_simulated || !t_joined) {
        lock.unlock();
        std::this_thread::sleep_until(t);
        return;
    }
    if (t > g_frame_time) {
        g_sleeping = true;
        g_wake_at = t;
        g_settled.notify_all();
        g_wake.wait(lock, [&] { return !g_simulated || g_frame_time >= t; });
        g_sleeping = false;
    }
    if (t > t_now) t_now = t;
}

void start_simulated() {
    std::lock_guard<std::mutex> lock(g_mutex);
    g_simulated = true;
    g_epoch = Clock::now();
    g_frame_time = g_epoch;
}

void expect_thread() {
    std::lock_guard<std::mutex> lock(g_mutex);
    ++g_threads;
    g_was_expected = true;
}

void join() {
    std::lock_guard<std::mutex> lock(g_mutex);
    t_joined = g_simulated;
    t_now = g_frame_time;
}

void leave() {
    std::lock_guard<std::mutex> lock(g_mutex);
    if (g_threads > 0) --g_threads;
    t_joined = false;
    g_settled.notify_all();
}

void advance_to(Clock::duration t) {
    std::unique_lock<std::mutex> lock(g_mutex);
    if (!g_simulated) return;
    g_frame_time = g_epoch + t;
    g_wake.notify_all();
    const bool settled = g_settled.wait_for(lock, std::chrono::seconds(30), [] {
        return g_threads == 0 || (g_sleeping && g_wake_at > g_frame_time);
    });
    if (!settled) std::cerr << "demo_clock: the demo's thread didn't settle within 30s" << std::endl;
}

bool thread_done() {
    std::lock_guard<std::mutex> lock(g_mutex);
    return g_was_expected && g_threads == 0;
}

void stop() {
    std::lock_guard<std::mutex> lock(g_mutex);
    g_simulated = false;
    g_wake.notify_all();
}

}  // namespace demo_clock
