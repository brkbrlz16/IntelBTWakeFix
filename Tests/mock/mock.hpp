//
//  mock.hpp: the parts of IOKit that IntelBTWakeFix uses, for a normal process.
//
//  The rules that matter for deadlocks and lost busy counts follow Apple's xnu
//  source (IOService.cpp, thread_call.c):
//    - _adjustBusy() walks to the root one arbitration lock at a time and DROPS a
//      -1 when the count is already 0. The mock records that as an error.
//    - A notifier's remove() waits for handlers running in other threads.
//    - Handlers run without an arbitration lock, but with the caller's gate held.
//    - Asking whether a service is open takes its arbitration lock.
//    - proc_find() fails for a process that has quit; its reference pins the pid.
//    - "First published" comes before the drivers start, "matched" after.
//    - reset() must not be called from a handler, which can run in the port's work loop,
//      and is refused while IOKit is still busy with the device or nobody has it open.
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
#include <functional>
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
enum : IOReturn { kIOReturnSuccess = 0, kIOReturnUnsupported = (int)0xe00002c7, kIOReturnNotOpen = (int)0xe00002cd, kIOReturnExclusiveAccess = (int)0xe00002c5, kIOReturnNotReady = (int)0xe00002d8, kIOReturnTimeout = (int)0xe00002d6,
                kIOReturnAborted = (int)0xe00002eb, kIOReturnNotResponding = (int)0xe00002ed };
enum : UInt32 {
    kIOMessageSystemWillSleep = 0xe0000280, kIOMessageSystemWillPowerOff = 0xe0000250,
    kIOMessageSystemWillRestart = 0xe0000310, kIOMessageSystemHasPoweredOn = 0xe0000300
};

namespace mock {
constexpr uint64_t kSpeed = 100;
inline std::atomic<int> errors {0};
inline std::atomic<int> liveObjects {0}, liveLocks {0}, liveCalls {0};
inline std::atomic<bool> bootArgOff {false}, bootArgNoKill {false}, bootArgNoReenum {true};     // most tests are about something else
inline std::atomic<int> failAlloc {-1};     // the n-th allocation from now on fails
inline bool allocFails() { int v = failAlloc.load(); return v >= 0 && failAlloc.fetch_sub(1) == 0; }
inline void error(const char *what) { errors++; fprintf(stderr, "    ERROR: %s\n", what); }
// Driver locks held by this thread
inline thread_local std::vector<void *> held;
inline thread_local int inHandler = 0;
inline std::atomic<int> quietMoments {0};      // how often the root became quiet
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
namespace mock { inline std::atomic<uint64_t> asleep {0}; }      // total sleep; the machine never really sleeps here
inline uint64_t mach_continuous_time() { return mach_absolute_time() + mock::asleep; }
inline void absolutetime_to_nanoseconds(uint64_t a, uint64_t *ns) { *ns = a; }
enum { kSecondScale = 1000000000 };
inline void clock_interval_to_deadline(uint32_t i, uint32_t scale, uint64_t *d) { *d = mach_absolute_time() + (uint64_t)i * scale; }
inline void IOLog(const char *, ...) {}
inline void IOSleep(unsigned ms) {
    if (!mock::held.empty()) mock::error("IOSleep with a driver lock held");
    if (mock::inHandler) mock::error("IOSleep in a notification handler");
    std::this_thread::sleep_for(std::chrono::nanoseconds((uint64_t)ms * 1000000 / mock::kSpeed));
}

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
class OSString : public OSObject { std::string v; public: explicit OSString(const std::string &t) : v(t) {} const char *getCStringNoCopy() const { return v.c_str(); } };
class OSBoolean : public OSObject { bool v; public: explicit OSBoolean(bool b) : v(b) {} bool getValue() const { return v; } };
class OSDictionary : public OSObject { public: std::string cls; };
class OSSymbol {};
inline OSSymbol matchedSym, terminatedSym, firstPublishSym;
inline const OSSymbol *gIOFirstPublishNotification = &firstPublishSym;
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
inline std::atomic<bool> holdEntered {false};  // thread_call_enter()ed calls don't get a thread while this is true
inline std::atomic<bool> holdStolen {false};  // ... and doesn't get any further until this is false
inline void timerThread() {
    while (!stopTimers) {
        ThreadCall *due = nullptr; void (*fn)(void *, void *) = nullptr; void *arg = nullptr;
        {
            std::lock_guard<std::mutex> g(callLock);
            for (auto *c : calls)
                if (c->pending && mach_absolute_time() >= c->when && !(c->when == 0 && holdEntered)) { due = c; c->pending = false; fn = c->fn; arg = c->arg; break; }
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
inline boolean_t thread_call_enter(thread_call_t c) { return thread_call_enter_delayed(c, 0); }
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
inline bool PE_parse_boot_argn(const char *n, void *, int) { return (!strcmp(n, "-ibtwakeoff") && mock::bootArgOff) || (!strcmp(n, "-ibtwakenokill") && mock::bootArgNoKill) || (!strcmp(n, "-ibtnoreenum") && mock::bootArgNoReenum); }

// --- processes -------------------------------------------------------------
struct Proc { std::string name; bool exiting = false; int refs = 0; };
typedef Proc *proc_t;
namespace mock {
inline std::mutex procLock;
inline std::map<int, Proc *> procs;
inline std::vector<int> killed;
inline std::atomic<int> procRefs {0};
inline void (*onKill)(int pid) = nullptr;       // stands in for launchd
inline int spawn(int pid, const char *name) { std::lock_guard<std::mutex> g(procLock); procs[pid] = new Proc {name}; return pid; }
inline void quit(int pid) { std::lock_guard<std::mutex> g(procLock); auto i = procs.find(pid); if (i == procs.end()) return; if (i->second->refs) i->second->exiting = true; else { delete i->second; procs.erase(i); } }
inline void clearProcs() { std::lock_guard<std::mutex> g(procLock); for (auto &p : procs) delete p.second; procs.clear(); killed.clear(); onKill = nullptr; }
inline void noLocks(const char *what) { if (!held.empty()) error(what); }
}
inline proc_t proc_find(int pid) {
    mock::noLocks("proc_find with a driver lock held");
    std::lock_guard<std::mutex> g(mock::procLock); auto i = mock::procs.find(pid);
    if (i == mock::procs.end()) return nullptr;
    i->second->refs++; mock::procRefs++; return i->second;
}
inline void proc_rele(proc_t p) { std::lock_guard<std::mutex> g(mock::procLock); if (p->refs-- <= 0) mock::error("process released too often"); mock::procRefs--; }
inline int proc_exiting(proc_t p) { std::lock_guard<std::mutex> g(mock::procLock); return p->exiting; }
inline void proc_name(int pid, char *buf, int size) { std::lock_guard<std::mutex> g(mock::procLock); auto i = mock::procs.find(pid); snprintf(buf, size, "%s", i == mock::procs.end() ? "" : i->second->name.c_str()); }
inline void proc_signal(int pid, int sig) {
    mock::noLocks("proc_signal with a driver lock held");
    void (*hook)(int);
    {
        std::lock_guard<std::mutex> g(mock::procLock);
        auto i = mock::procs.find(pid);
        if (i == mock::procs.end() || i->second->name != "bluetoothd") mock::error("signal sent to the wrong process");
        else i->second->exiting = true;
        if (sig != 9) mock::error("unexpected signal");
        mock::killed.push_back(pid); hook = mock::onKill;
    }
    if (hook) hook(pid);
}

// --- services --------------------------------------------------------------
class IORegistryPlane {};
inline IORegistryPlane servicePlane;
inline const IORegistryPlane *gIOServicePlane = &servicePlane;
enum { kIORegistryIterateRecursively = 1 };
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
inline std::list<IOService *> published;        // and those whose drivers are still starting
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
        mock::inHandler++;
        call();
        mock::inHandler--;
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
    std::string creator;                        // IOUserClientCreator
    std::vector<IOService *> children;
    std::atomic<bool> firmware {true}, inactive {false};
    std::atomic<uint64_t> entryId {0};
    uint64_t getRegistryEntryID() { return entryId; }
    bool isInactive() const { return inactive; }
    bool open(IOService *who) { mock::noLocks("open with a driver lock held"); std::lock_guard<std::recursive_mutex> g(arbitration); if (owner && owner != who) return false; owner = who; return true; }
    void close(IOService *who) { mock::noLocks("close with a driver lock held"); std::lock_guard<std::recursive_mutex> g(arbitration); if (owner != who) mock::error("closed by someone who didn't have it open"); owner = nullptr; }
    IOService *owner = nullptr;                 // who has it open
    std::mutex propLock; std::map<std::string, std::string> props;

    virtual bool start(IOService *) { return true; }
    virtual void stop(IOService *) {}
    ~IOService() override { for (auto *c : children) c->release(); }
    IOService *add(IOService *c) { c->parent = this; children.push_back(c); return c; }
    IOService *getProvider() const { return parent; }
    const void *metaCast(const char *c) const { return cls == c ? this : nullptr; }
    bool isOpen(const IOService *who = nullptr) {
        mock::noLocks("isOpen with a driver lock held");
        std::lock_guard<std::recursive_mutex> g(arbitration); return who ? owner == who : owner != nullptr;
    }
    OSObject *copyProperty(const char *k) {
        if (!strcmp(k, "IOUserClientCreator")) return creator.empty() ? nullptr : new OSString(creator);
        if (!strcmp(k, "FirmwareLoaded")) return firmware ? new OSBoolean(true) : nullptr;
        auto i = numbers.find(k); return i == numbers.end() ? nullptr : new OSNumber(i->second); }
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
            if (nowQuiet && !next->parent) mock::quietMoments++;
            delta = nowQuiet ? -1 : 1;
            next = (wasQuiet || nowQuiet) ? next->parent : nullptr;
        }
        if (mock::afterBusy) mock::afterBusy(this, asked);
        mock::yield();
    }
    uint32_t getBusyState() { return busyState(); }
    uint32_t power = 2; uint32_t getPowerState() { return power; }
    IOReturn waitQuiet(uint64_t ns) {
        mock::noLocks("waitQuiet with a driver lock held");
        if (mock::inHandler) mock::error("waitQuiet in a notification handler");
        if (ns >= 41000000000ull) mock::error("waitQuiet without a sensible limit");
        return quietWithin(ns / 1000000) ? kIOReturnSuccess : kIOReturnTimeout;
    }
    uint32_t busyState() { std::lock_guard<std::recursive_mutex> g(arbitration); return busy; }
    // IOKitWaitQuiet() on the root; ms of kernel time
    bool quietWithin(uint64_t ms) {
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
            auto take = [&](std::list<IOService *> &l) { for (auto *s : l) if (s->cls == n->cls) { s->retain(); existing.push_back(s); } };
            if (type == gIOMatchedNotification) take(mock::services);
            if (type == gIOFirstPublishNotification) { take(mock::published); take(mock::services); }
        }
        for (auto *s : existing) { n->invoke([&] { h(target, nullptr, s, n); }); s->release(); }
        return n;
    }
};
namespace StandardUSB { struct ConfigurationDescriptor { uint8_t head[7]; uint8_t bmAttributes; uint8_t bMaxPower; }; }
class IOUSBHostDevice : public IOService {
public:
    StandardUSB::ConfigurationDescriptor config {{}, 0xA0, 50}; bool hasConfig = true;
    std::function<IOReturn()> onReset; std::atomic<int> resets {0};
    const StandardUSB::ConfigurationDescriptor *getConfigurationDescriptor(uint8_t index) { mock::noLocks("descriptor read with a driver lock held"); return hasConfig && index == 0 ? &config : nullptr; }
    IOReturn reset() {
        mock::noLocks("reset with a driver lock held");
        if (mock::inHandler) mock::error("reset from a notification handler");
        resets++; mock::yield();
        if (busyState() || !isOpen()) return kIOReturnNotReady;     // what the real one is suspected to do
        return onReset ? onReset() : kIOReturnNotResponding;
    }
};
class OSOrderedSet : public OSObject {
public:
    std::vector<IOService *> v;
    ~OSOrderedSet() override { for (auto *s : v) s->release(); }
    OSObject *getObject(unsigned i) const { return i < v.size() ? v[i] : nullptr; }
    bool containsObject(const OSObject *o) const { for (auto *s : v) if (s == o) return true; return false; }
};
class IORegistryIterator : public OSObject {
    IOService *root = nullptr;
    static void walk(IOService *s, OSOrderedSet *out) { for (auto *c : s->children) { c->retain(); out->v.push_back(c); walk(c, out); } }
public:
    static IORegistryIterator *iterateOver(IOService *s, const IORegistryPlane *, unsigned) {
        mock::noLocks("registry walk with a driver lock held");
        if (mock::allocFails()) return nullptr;
        auto *i = new IORegistryIterator; i->root = s; return i;
    }
    OSOrderedSet *iterateAll() { if (mock::allocFails()) return nullptr; auto *o = new OSOrderedSet; walk(root, o); return o; }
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
