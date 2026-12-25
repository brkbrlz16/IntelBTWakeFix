//
//  mock.hpp: the parts of IOKit that IntelBTWakeFix uses, for a normal process.
//
//  The rules that matter for deadlocks and lost busy counts follow Apple's xnu
//  source (IOService.cpp, thread_call.c):
//    - _adjustBusy() walks to the root one arbitration lock at a time and DROPS a
//      -1 when the count is already 0. The mock records that as an error.
//    - A notifier's remove() waits for handlers running in other threads.
//    - Handlers run without an arbitration lock, but with the caller's gate held.
//    - thread_call_enter_delayed() returns true if the call was already pending;
//      thread_call_cancel() doesn't wait for a running call.
//
//  Time runs kSpeed times faster, so the 5 s limit takes 50 ms.
//
#pragma once
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <list>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>
#include <algorithm>

typedef uint32_t UInt32;
typedef int32_t SInt32;
typedef int IOReturn;
typedef size_t vm_size_t;
typedef uint32_t IOOptionBits;
typedef bool boolean_t;
enum : IOReturn { kIOReturnSuccess = 0, kIOReturnUnsupported = (int)0xe00002c7 };
enum : UInt32 {
    kIOMessageSystemWillSleep = 0xe0000280, kIOMessageSystemWillPowerOff = 0xe0000250,
    kIOMessageSystemWillRestart = 0xe0000310, kIOMessageSystemHasPoweredOn = 0xe0000300
};

namespace mock {
constexpr uint64_t kSpeed = 100;
inline std::atomic<int> errors {0};
inline std::atomic<int> liveObjects {0}, liveLocks {0}, liveCalls {0};
inline std::atomic<bool> bootArgOff {false};
inline std::atomic<int> failAlloc {-1};     // the n-th allocation from now on fails
inline bool allocFails() { int v = failAlloc.load(); return v >= 0 && failAlloc.fetch_sub(1) == 0; }
inline void error(const char *what) { errors++; fprintf(stderr, "    ERROR: %s\n", what); }
// Driver locks held by this thread
inline thread_local std::vector<void *> held;
inline std::mutex orderLock;
inline std::set<std::pair<void *, void *>> order;
// Random short pauses at the places where another thread could get in between
inline std::atomic<bool> chaos {false};
inline void yield() {
    if (!chaos) return;
    static thread_local unsigned s = (unsigned)std::hash<std::thread::id>()(std::this_thread::get_id());
    s = s * 1103515245u + 12345u;
    unsigned r = (s >> 16) & 31;
    if (r < 6) std::this_thread::yield();
    else if (r < 9) std::this_thread::sleep_for(std::chrono::microseconds(r * 15));
}
}

// --- time ------------------------------------------------------------------
inline uint64_t mach_absolute_time() {
    return (uint64_t)std::chrono::steady_clock::now().time_since_epoch().count() * mock::kSpeed;
}
inline void absolutetime_to_nanoseconds(uint64_t a, uint64_t *ns) { *ns = a; }
enum { kSecondScale = 1000000000 };
inline void clock_interval_to_deadline(uint32_t i, uint32_t scale, uint64_t *d) { *d = mach_absolute_time() + (uint64_t)i * scale; }
inline void IOLog(const char *, ...) {}

// --- locks -----------------------------------------------------------------
struct IOLock { std::mutex m; };
inline IOLock *IOLockAlloc() { if (mock::allocFails()) return nullptr; mock::liveLocks++; return new IOLock; }
inline void IOLockFree(IOLock *l) {
    if (!l->m.try_lock()) mock::error("lock freed while held"); else l->m.unlock();
    mock::liveLocks--; delete l;
}
inline void IOLockLock(IOLock *l) {
    for (void *h : mock::held) {
        if (h == l) { mock::error("driver lock taken twice by one thread"); abort(); }
        std::lock_guard<std::mutex> g(mock::orderLock);
        mock::order.insert({h, l});
        if (mock::order.count({l, h})) mock::error("driver locks taken in both orders");
    }
    mock::yield();
    l->m.lock();
    mock::held.push_back(l);
}
inline void IOLockUnlock(IOLock *l) {
    mock::held.erase(std::find(mock::held.begin(), mock::held.end(), (void *)l));
    l->m.unlock();
    mock::yield();
}

// --- objects ---------------------------------------------------------------
class OSObject {
    std::atomic<int> refs {1};
public:
    OSObject() { mock::liveObjects++; }
    virtual ~OSObject() { mock::liveObjects--; }
    virtual void free() { delete this; }
    void retain() { if (refs.fetch_add(1) <= 0) mock::error("retain of a freed object"); }
    void release() { int r = refs.fetch_sub(1); if (r == 1) free(); else if (r <= 0) mock::error("released too often"); }
    int refCount() const { return refs; }
};
class OSNumber : public OSObject { uint64_t v; public: explicit OSNumber(uint64_t n) : v(n) {} uint32_t unsigned32BitValue() const { return (uint32_t)v; } };
class OSString : public OSObject {};
class OSDictionary : public OSObject { public: std::string cls; };
class OSSymbol {};
inline OSSymbol matchedSym, terminatedSym;
inline const OSSymbol *gIOMatchedNotification = &matchedSym, *gIOTerminatedNotification = &terminatedSym;
#define OSDynamicCast(T, o) dynamic_cast<T *>(o)
#define OSSafeReleaseNULL(o) do { if (o) { (o)->release(); (o) = nullptr; } } while (0)
#define OSDeclareDefaultStructors(C)
#define OSDefineMetaClassAndStructors(C, S)

// --- thread calls ----------------------------------------------------------
typedef void *thread_call_param_t;
struct ThreadCall { void (*fn)(void *, void *); void *arg; bool pending = false; uint64_t when = 0; int running = 0; };
typedef ThreadCall *thread_call_t;
namespace mock {
inline std::mutex callLock;
inline std::list<ThreadCall *> calls;
inline std::atomic<bool> stopTimers {false};
inline std::atomic<int> callsRunning {0};
inline std::atomic<bool> stealCalls {false};  // cancel comes too late: the call has just started running ...
inline std::atomic<bool> holdStolen {false};  // ... and doesn't get any further until this is false
inline void timerThread() {
    while (!stopTimers) {
        ThreadCall *due = nullptr; void (*fn)(void *, void *) = nullptr; void *arg = nullptr;
        {
            std::lock_guard<std::mutex> g(callLock);
            for (auto *c : calls)
                if (c->pending && mach_absolute_time() >= c->when) { due = c; c->pending = false; fn = c->fn; arg = c->arg; break; }
            if (due) callsRunning++;
        }
        if (due) { std::thread([fn, arg] { yield(); fn(arg, nullptr); callsRunning--; }).detach(); }
        else std::this_thread::sleep_for(std::chrono::microseconds(50));
    }
}
}
inline thread_call_t thread_call_allocate(void (*fn)(void *, void *), void *arg) {
    if (mock::allocFails()) return nullptr;
    auto *c = new ThreadCall {fn, arg};
    std::lock_guard<std::mutex> g(mock::callLock); mock::calls.push_back(c); mock::liveCalls++; return c;
}
inline boolean_t thread_call_enter_delayed(thread_call_t c, uint64_t d) {
    std::lock_guard<std::mutex> g(mock::callLock); bool was = c->pending; c->pending = true; c->when = d; return was;
}
inline boolean_t thread_call_cancel(thread_call_t c) {
    std::lock_guard<std::mutex> g(mock::callLock);
    if (c->pending && mock::stealCalls) {
        c->pending = false; mock::callsRunning++;
        std::thread([fn = c->fn, arg = c->arg] {
            while (mock::holdStolen) std::this_thread::sleep_for(std::chrono::microseconds(50));
            fn(arg, nullptr); mock::callsRunning--; }).detach();
        return false;
    }
    bool was = c->pending; c->pending = false; return was;
}
inline boolean_t thread_call_free(thread_call_t c) {
    std::lock_guard<std::mutex> g(mock::callLock);
    if (c->pending) { mock::error("timer freed while armed"); return false; }
    mock::calls.remove(c); mock::liveCalls--; delete c; return true;
}
inline bool PE_parse_boot_argn(const char *n, void *, int) { return !strcmp(n, "-ibtwakeoff") && mock::bootArgOff; }

// --- services --------------------------------------------------------------
class IOService;
class IONotifier;
namespace mock { inline void (*afterBusy)(IOService *, SInt32) = nullptr; }   // lets a test pause a thread there
typedef bool (*IOServiceMatchingNotificationHandler)(void *, void *, IOService *, IONotifier *);
typedef IOReturn (*IOServiceInterestHandler)(void *, void *, UInt32, IOService *, void *, vm_size_t);

namespace mock {
inline std::mutex notifyLock;                   // LOCKWRITENOTIFY
inline std::condition_variable notifyWake;
inline std::list<IONotifier *> notifiers;
inline std::list<IOService *> services;         // matched USB devices
}
class IONotifier : public OSObject {
public:
    const OSSymbol *type = nullptr; std::string cls;
    IOServiceMatchingNotificationHandler handler = nullptr; IOServiceInterestHandler interest = nullptr;
    void *target = nullptr; bool enabled = true; std::list<std::thread::id> running;
    void remove() {
        if (!mock::held.empty()) mock::error("notifier removed with a driver lock held");
        {
            std::unique_lock<std::mutex> g(mock::notifyLock);
            mock::notifiers.remove(this);
            enabled = false;
            mock::notifyWake.wait(g, [this] {
                for (auto &t : running) if (t != std::this_thread::get_id()) return false;
                return true; });
        }
        release();
    }
    template <typename F> void invoke(F call) {
        {
            std::lock_guard<std::mutex> g(mock::notifyLock);
            if (!enabled) return;
            running.push_back(std::this_thread::get_id());
        }
        call();
        std::lock_guard<std::mutex> g(mock::notifyLock);
        running.erase(std::find(running.begin(), running.end(), std::this_thread::get_id()));
        mock::notifyWake.notify_all();
    }
};

class IOService : public OSObject {
public:
    std::recursive_mutex arbitration;
    IOService *parent = nullptr;
    uint32_t busy = 0;
    std::condition_variable_any quiet;
    std::string cls = "IOService";
    std::map<std::string, uint32_t> numbers;
    std::mutex propLock; std::map<std::string, std::string> props;

    virtual bool start(IOService *) { return true; }
    virtual void stop(IOService *) {}
    OSObject *copyProperty(const char *k) { auto i = numbers.find(k); return i == numbers.end() ? nullptr : new OSNumber(i->second); }
    bool setProperty(const char *k, const char *v) { std::lock_guard<std::mutex> g(propLock); props[k] = v; return true; }
    bool setProperty(const char *k, unsigned long long v, unsigned) { return setProperty(k, std::to_string(v).c_str()); }
    std::string prop(const char *k) { std::lock_guard<std::mutex> g(propLock); return props[k]; }

    void adjustBusy(SInt32 delta) {
        if (!mock::held.empty()) mock::error("adjustBusy called with a driver lock held");
        mock::yield();
        const SInt32 asked = delta;
        IOService *next = this;
        while (next && delta) {
            std::lock_guard<std::recursive_mutex> g(next->arbitration);
            bool wasQuiet = next->busy == 0;
            if (delta < 0 && wasQuiet) mock::error("bad busy count: a -1 came before its +1, the +1 now stays for good");
            else next->busy += delta;
            bool nowQuiet = next->busy == 0;
            if (nowQuiet) next->quiet.notify_all();
            delta = nowQuiet ? -1 : 1;
            next = (wasQuiet || nowQuiet) ? next->parent : nullptr;
        }
        if (mock::afterBusy) mock::afterBusy(this, asked);
        mock::yield();
    }
    uint32_t busyState() { std::lock_guard<std::recursive_mutex> g(arbitration); return busy; }
    // IOKitWaitQuiet() on the root; ms of kernel time
    bool waitQuiet(uint64_t ms) {
        std::unique_lock<std::recursive_mutex> g(arbitration);
        return quiet.wait_for(g, std::chrono::nanoseconds(ms * 1000000 / mock::kSpeed), [this] { return busy == 0; });
    }

    static OSDictionary *serviceMatching(const char *c) { if (mock::allocFails()) return nullptr; auto *d = new OSDictionary; d->cls = c; return d; }
    static IONotifier *addMatchingNotification(const OSSymbol *type, OSDictionary *m, IOServiceMatchingNotificationHandler h, void *target) {
        if (mock::allocFails()) return nullptr;
        auto *n = new IONotifier; n->type = type; n->cls = m->cls; n->handler = h; n->target = target;
        std::vector<IOService *> existing;
        {
            std::lock_guard<std::mutex> g(mock::notifyLock);
            mock::notifiers.push_back(n);
            if (type == gIOMatchedNotification) for (auto *s : mock::services) if (s->cls == n->cls) { s->retain(); existing.push_back(s); }
        }
        for (auto *s : existing) { n->invoke([&] { h(target, nullptr, s, n); }); s->release(); }
        return n;
    }
};
inline IONotifier *registerPrioritySleepWakeInterest(IOServiceInterestHandler h, void *target) {
    if (mock::allocFails()) return nullptr;
    auto *n = new IONotifier; n->interest = h; n->target = target;
    std::lock_guard<std::mutex> g(mock::notifyLock); mock::notifiers.push_back(n); return n;
}

namespace mock {
inline std::vector<IONotifier *> collect(const OSSymbol *type, bool interest) {
    std::lock_guard<std::mutex> g(notifyLock);
    std::vector<IONotifier *> v;
    for (auto *n : notifiers) if (interest ? n->interest != nullptr : n->type == type) { n->retain(); v.push_back(n); }
    return v;
}
inline void deliver(const OSSymbol *type, IOService *s) {
    for (auto *n : collect(type, false)) { yield(); if (n->cls == s->cls) n->invoke([&] { n->handler(n->target, nullptr, s, n); }); n->release(); }
}
inline IOReturn power(UInt32 msg) {
    IOReturn r = 0;
    for (auto *n : collect(nullptr, true)) { n->invoke([&] { r = n->interest(n->target, nullptr, msg, nullptr, nullptr, 0); }); n->release(); }
    return r;
}
}
