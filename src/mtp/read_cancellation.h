#pragma once
#include "mtp/library.h"
#include <objbase.h>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <set>
#include <thread>
#include <utility>

namespace phoneshrink::mtp {
class CancelDispatcher {
    static std::mutex &regLock() { static auto *m = new std::mutex; return *m; }
    static std::set<CancelDispatcher *> &reg() { static auto *r = new std::set<CancelDispatcher *>; return *r; }
    std::mutex lock;
    std::condition_variable wake, idle;
    bool stopping = false, active = false, invoking = false;
    Ticket ticket;
    std::function<void()> cancelFn;
    std::thread worker;
public:
    static void notifyAll() {
        std::lock_guard g(regLock());
        for (auto *d : reg()) {
            std::lock_guard dl(d->lock);
            d->wake.notify_all();
        }
    }
    CancelDispatcher() : worker([this] {
        if (FAILED(CoInitializeEx(nullptr, COINIT_MULTITHREADED))) return;
        struct Apt { ~Apt() { CoUninitialize(); } } apt;
        using namespace std::chrono_literals;
        std::unique_lock g(lock);
        while (!stopping) {
            if (!active) { wake.wait(g, [this] { return stopping || active; }); continue; }
            if (ticket && *ticket) {
                auto fn = cancelFn; invoking = true; g.unlock();
                if (fn) fn();
                fn = {};
                g.lock(); invoking = false; idle.notify_all();
                if (!stopping && active) wake.wait_for(g, 100ms, [this] { return stopping || !active; });
            } else wake.wait_for(g, 50ms, [this] { return stopping || !active || (ticket && *ticket); });
        }
    }) { std::lock_guard g(regLock()); reg().insert(this); }
    CancelDispatcher(const CancelDispatcher &) = delete;
    ~CancelDispatcher() {
        { std::lock_guard g(regLock()); reg().erase(this); }
        { std::lock_guard g(lock); stopping = true; active = false; }
        wake.notify_all();
        if (worker.joinable()) worker.join();
    }
    void arm(Ticket t, std::function<void()> fn) {
        std::unique_lock g(lock); idle.wait(g, [this] { return !invoking; });
        ticket = std::move(t); cancelFn = std::move(fn); active = true; wake.notify_one();
    }
    void disarm() {
        std::unique_lock g(lock); active = false; wake.notify_one();
        idle.wait(g, [this] { return !invoking; });
        ticket.reset(); cancelFn = {};
    }
};
class ReadCancellation {
    CancelDispatcher *dispatcher = nullptr;
public:
    ReadCancellation() = default;
    ReadCancellation(CancelDispatcher &d, const Ticket &t, std::function<void()> fn) : dispatcher(&d) { dispatcher->arm(t, std::move(fn)); }
    ReadCancellation(const ReadCancellation &) = delete;
    ReadCancellation &operator=(const ReadCancellation &) = delete;
    ReadCancellation(ReadCancellation &&o) noexcept : dispatcher(std::exchange(o.dispatcher, nullptr)) {}
    ~ReadCancellation() { if (dispatcher) dispatcher->disarm(); }
};
}
