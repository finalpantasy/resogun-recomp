// SPDX-License-Identifier: GPL-2.0-or-later
// Kernel::Thread (gpu/shim/core/libraries/kernel/threads.h): the joins AvPlayer makes from several
// threads at once. A stop has to reach a thread that another thread is already joining; without
// that the title's opening movie froze the game when it ended.
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <thread>

#include "core/libraries/kernel/threads.h"

extern "C" void runtime_thread_attach_host(const char*) {}

using namespace std::chrono_literals;
using Libraries::Kernel::Thread;

// A check that fails ends the process at once: threads of the failed case may still be blocked,
// and returning from main would wait for them forever.
static void Check(bool ok, const char* what) {
    if (ok) return;
    std::fprintf(stderr, "hle-thread-test: FAILED: %s\n", what);
    std::fflush(stderr);
    std::_Exit(1);
}

static bool Within(std::chrono::milliseconds limit, const std::atomic_bool& flag) {
    const auto end = std::chrono::steady_clock::now() + limit;
    while (!flag && std::chrono::steady_clock::now() < end) std::this_thread::sleep_for(1ms);
    return flag;
}

// Waits for a stop request, as an AvPlayer decoder does for packets that never come.
static void WaitForStop(std::stop_token stop) {
    std::mutex mutex;
    std::condition_variable_any cv;
    std::unique_lock lock(mutex);
    cv.wait(lock, stop, [] { return false; });
}

int main() {
    // Stop from the owner: the thread ends and is joined.
    {
        std::atomic_bool done = false;
        Thread thread;
        thread.Run([&](std::stop_token stop) {
            WaitForStop(stop);
            done = true;
        });
        Check(thread.Joinable(), "a started thread is joinable");
        thread.Stop();
        Check(done, "Stop waits for the thread to end");
        Check(!thread.Joinable(), "a stopped thread is not joinable");
        thread.Stop(); // nothing left to stop
    }

    // The opening movie's end: the demuxer joins a decoder that waits for packets, then the
    // game stops the decoder and the demuxer. Both stops have to get through.
    {
        std::atomic_bool decoder_done = false, demuxer_joining = false, demuxer_done = false;
        Thread decoder, demuxer;
        decoder.Run([&](std::stop_token stop) {
            WaitForStop(stop);
            decoder_done = true;
        });
        demuxer.Run([&](std::stop_token) {
            demuxer_joining = true;
            decoder.Join();
            demuxer_done = true;
            demuxer.Join(); // a thread joining itself only detaches
        });
        Check(Within(5000ms, demuxer_joining), "the demuxer starts");
        while (decoder.Joinable()) std::this_thread::sleep_for(1ms); // the demuxer has taken it
        std::this_thread::sleep_for(50ms);
        Check(!decoder_done, "a join alone does not stop the thread");

        std::atomic_bool stopped = false;
        std::thread game([&] {
            decoder.Stop();
            demuxer.Stop();
            stopped = true;
        });
        Check(Within(5000ms, stopped), "Stop reaches a thread that another thread is joining");
        game.join();
        Check(decoder_done && demuxer_done, "both threads ended before Stop returned");
    }

    // Run on a running thread stops and replaces it.
    {
        std::atomic_int ended = 0;
        Thread thread;
        for (int i = 0; i < 3; ++i) {
            thread.Run([&](std::stop_token stop) {
                WaitForStop(stop);
                ++ended;
            });
        }
        Check(ended == 2, "Run ends the thread it replaces");
        thread.Stop();
        Check(ended == 3, "the last thread ends on Stop");
    }

    std::puts("hle-thread-test: ok");
    return 0;
}
