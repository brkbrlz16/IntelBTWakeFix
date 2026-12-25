//
//  Runs the real driver code against a small model of IOKit (mock/mock.hpp).
//
//    c++ -std=c++17 -pthread -g -fsanitize=address,undefined -ITests/mock Tests/wakefix_test.cpp -o t && ./t
//    c++ -std=c++17 -pthread -g -fsanitize=thread            -ITests/mock Tests/wakefix_test.cpp -o t && ./t
//
#include "mock.hpp"
#define private public      // the tests look at the driver's state
#include "../IntelBTWakeFix/IntelBTWakeFix.hpp"
#undef private
#include "../IntelBTWakeFix/IntelBTWakeFix.cpp"

using namespace std::chrono;
static int failures = 0;
#define CHECK(c) do { if (!(c)) { failures++; fprintf(stderr, "    FAILED line %d: %s\n", __LINE__, #c); } } while (0)
// Kernel milliseconds
static void sleepMs(uint64_t ms) { std::this_thread::sleep_for(nanoseconds(ms * 1000000 / mock::kSpeed)); }

struct System {
    IOService *root = new IOService, *resources = new IOService;
    IntelBTWakeFix *fix = nullptr;
    std::recursive_mutex usbGate;       // the USB controller's work loop
    System() { resources->parent = root; }
    bool startFix() {
        fix = new IntelBTWakeFix();     // IOKit zeroes objects; () does it here
        fix->parent = resources;
        return fix->start(resources);
    }
    void stopFix() { fix->stop(resources); }
    ~System() { if (fix) fix->release(); resources->release(); root->release(); }
};

struct Usb : IOService {
    Usb(IOService *root, uint32_t vendor, uint32_t cls_) { parent = root; cls = "IOUSBHostDevice"; numbers["idVendor"] = vendor; numbers["bDeviceClass"] = cls_; }
};
// As the USB stack does it: with its gate held, on the caller's thread
static void unplug(System &s, Usb *d) {
    std::lock_guard<std::recursive_mutex> g(s.usbGate);
    { std::lock_guard<std::mutex> n(mock::notifyLock); mock::services.remove(d); }
    d->adjustBusy(1);
    mock::deliver(gIOTerminatedNotification, d);
    d->adjustBusy(-1);
}
// As doServiceMatch() does it: busy while drivers start, then "matched", then not busy
static void plug(System &s, Usb *d, uint64_t firmwareMs = 0) {
    (void)s;
    d->adjustBusy(1);
    if (firmwareMs) sleepMs(firmwareMs);
    { std::lock_guard<std::mutex> n(mock::notifyLock); mock::services.push_back(d); }
    mock::deliver(gIOMatchedNotification, d);
    d->adjustBusy(-1);
}
static void drainTimers() { for (int i = 0; i < 20000 && mock::callsRunning; i++) std::this_thread::sleep_for(microseconds(50)); sleepMs(100); }

static void wake_controller_returns() {
    System s; CHECK(s.startFix());
    Usb *bt = new Usb(s.root, 0x8087, 0xE0); plug(s, bt);
    CHECK(s.root->busyState() == 0);
    unplug(s, bt);
    CHECK(s.root->busyState() == 1);
    // bluetoothd: restarts 50 ms later and waits for IOKit to be quiet
    std::atomic<bool> found {false}, done {false};
    std::thread bluetoothd([&] {
        sleepMs(50);
        CHECK(s.root->waitQuiet(60000));
        std::lock_guard<std::mutex> n(mock::notifyLock);
        for (auto *d : mock::services) if (d->numbers["idVendor"] == 0x8087) found = true;
        done = true; });
    sleepMs(260); CHECK(!done);
    Usb *again = new Usb(s.root, 0x8087, 0xE0); plug(s, again, 900);
    bluetoothd.join();
    CHECK(found); CHECK(s.root->busyState() == 0);
    CHECK(s.fix->prop("Waits") == "1"); CHECK(s.fix->prop("EndedControllerBack") == "1"); CHECK(s.fix->prop("LastResult") == "controller back");
    CHECK(atoi(s.fix->prop("LastWaitMs").c_str()) >= 1100);
    CHECK(s.fix->refCount() == 1);      // the timer gave its reference back
    s.stopFix(); drainTimers();
    { std::lock_guard<std::mutex> n(mock::notifyLock); mock::services.clear(); }
    bt->release(); again->release();
}

static void controller_never_returns() {
    System s; CHECK(s.startFix());
    Usb *bt = new Usb(s.root, 0x8087, 0xE0); plug(s, bt); unplug(s, bt);
    uint64_t t = mach_absolute_time();
    CHECK(!s.root->waitQuiet(4000));
    CHECK(s.root->waitQuiet(60000));
    CHECK((mach_absolute_time() - t) / 1000000 >= 4900);
    drainTimers();
    CHECK(s.fix->prop("EndedTimeLimit") == "1"); CHECK(s.fix->prop("LastResult") == "time limit reached");
    CHECK(s.fix->refCount() == 1);
    // A controller that comes back after the limit changes nothing
    plug(s, bt); CHECK(s.root->busyState() == 0); CHECK(s.fix->prop("EndedControllerBack") == "0");
    s.stopFix(); { std::lock_guard<std::mutex> n(mock::notifyLock); mock::services.clear(); }
    bt->release();
}

static void other_devices_are_ignored() {
    System s; CHECK(s.startFix());
    uint32_t ids[][2] = {{0x3277, 0xEF}, {0x27c6, 0xEF}, {0x1a40, 0x09}, {0x8087, 0x09}, {0x0a5c, 0xE0}};
    for (auto &id : ids) { Usb *d = new Usb(s.root, id[0], id[1]); plug(s, d); unplug(s, d); CHECK(s.root->busyState() == 0); d->release(); }
    Usb *bare = new Usb(s.root, 0, 0); bare->numbers.clear(); plug(s, bare); unplug(s, bare); CHECK(s.root->busyState() == 0); bare->release();
    // and they don't end a wait either
    Usb *bt = new Usb(s.root, 0x8087, 0xE0); plug(s, bt); unplug(s, bt);
    Usb *cam = new Usb(s.root, 0x3277, 0xEF); plug(s, cam); CHECK(s.root->busyState() == 1);
    plug(s, bt); CHECK(s.root->busyState() == 0); CHECK(s.fix->prop("Waits") == "1");
    s.stopFix(); { std::lock_guard<std::mutex> n(mock::notifyLock); mock::services.clear(); }
    bt->release(); cam->release();
}

static void flapping_keeps_one_deadline() {
    System s; CHECK(s.startFix());
    Usb *a = new Usb(s.root, 0x8087, 0xE0), *b = new Usb(s.root, 0x8087, 0xE0);
    plug(s, a); plug(s, b); unplug(s, a);
    uint64_t t = mach_absolute_time(); sleepMs(3000); unplug(s, b);     // second drop during the wait
    CHECK(s.root->busyState() == 1);
    CHECK(s.root->waitQuiet(60000));
    uint64_t ms = (mach_absolute_time() - t) / 1000000; CHECK(ms >= 4900); CHECK(ms < 7900);
    drainTimers(); CHECK(s.fix->refCount() == 1);
    s.stopFix(); a->release(); b->release();
}

static void late_timer_spares_the_next_wait() {
    System s; CHECK(s.startFix());
    Usb *bt = new Usb(s.root, 0x8087, 0xE0); plug(s, bt); unplug(s, bt);
    mock::holdStolen = true;
    mock::stealCalls = true; plug(s, bt); mock::stealCalls = false;     // too late to cancel: the timer already runs
    unplug(s, bt);                                                      // the next wait begins ...
    mock::holdStolen = false;                                           // ... and only then the old timer gets the lock
    drainTimers();
    CHECK(s.root->busyState() == 1);        // the old timer didn't end it
    CHECK(s.root->waitQuiet(60000));        // and it still has a timer of its own
    drainTimers(); CHECK(s.fix->refCount() == 1); CHECK(s.fix->prop("EndedTimeLimit") == "1");
    s.stopFix(); bt->release();
}

static void shutdown_ends_and_blocks_waits() {
    System s; CHECK(s.startFix());
    Usb *bt = new Usb(s.root, 0x8087, 0xE0); plug(s, bt); unplug(s, bt);
    CHECK(mock::power(kIOMessageSystemWillSleep) == kIOReturnUnsupported); CHECK(s.root->busyState() == 1);
    CHECK(mock::power(kIOMessageSystemHasPoweredOn) == kIOReturnUnsupported); CHECK(s.root->busyState() == 1);
    mock::power(kIOMessageSystemWillRestart); CHECK(s.root->busyState() == 0);
    plug(s, bt); unplug(s, bt); CHECK(s.root->busyState() == 0);
    s.stopFix(); drainTimers(); CHECK(s.fix->refCount() == 1); bt->release();
}

static void stop_during_a_wait() {
    System s; CHECK(s.startFix());
    Usb *bt = new Usb(s.root, 0x8087, 0xE0); plug(s, bt); unplug(s, bt);
    s.stopFix(); CHECK(s.root->busyState() == 0); CHECK(s.fix->refCount() == 1); CHECK(mock::notifiers.empty());
    bt->release();
}

// stop() while a "device gone" handler is between raising the busy count and taking the lock
static IOService *pausedFix;
static std::atomic<int> pausedAt;
static void handler_running_during_stop() {
    System s; CHECK(s.startFix());
    Usb *bt = new Usb(s.root, 0x8087, 0xE0); plug(s, bt);
    pausedFix = s.fix; pausedAt = 0;
    mock::afterBusy = [](IOService *who, SInt32 delta) {
        if (who != pausedFix || delta < 0) return;
        pausedAt = 1;
        // Go on once stop() has reached remove() and waits for this handler
        for (;;) {
            { std::lock_guard<std::mutex> g(mock::notifyLock); if (mock::notifiers.size() < 3) break; }
            std::this_thread::sleep_for(microseconds(50));
        }
        sleepMs(50);
    };
    std::thread usb([&] { unplug(s, bt); });
    while (!pausedAt) std::this_thread::sleep_for(microseconds(20));
    s.stopFix();
    CHECK(s.fix->busyState() == 0);     // nothing may begin after stop()
    usb.join(); mock::afterBusy = nullptr;
    CHECK(s.root->busyState() == 0); CHECK(s.fix->refCount() == 1);
    bt->release();
}

static void off_switch_and_failed_starts() {
    { System s; mock::bootArgOff = true; CHECK(!s.startFix()); mock::bootArgOff = false; CHECK(mock::notifiers.empty()); }
    for (int n = 0; n < 7; n++) {       // 2 locks, timer, power, dictionary, 2 notifications
        System s; mock::failAlloc = n; CHECK(!s.startFix()); mock::failAlloc = -1;
        CHECK(mock::notifiers.empty()); CHECK(s.root->busyState() == 0); CHECK(s.fix->refCount() == 1);
    }
    System s; mock::failAlloc = 7; CHECK(s.startFix()); mock::failAlloc = -1; s.stopFix();
}

static void diagnostics() {
    System s; CHECK(s.startFix());
    CHECK(s.fix->prop("LastResult") == "none yet"); CHECK(s.fix->prop("RecentWaitsMs") == "");
    Usb *bt = new Usb(s.root, 0x8087, 0xE0); plug(s, bt);
    for (int i = 0; i < 11; i++) { unplug(s, bt); plug(s, bt); }
    std::string r = s.fix->prop("RecentWaitsMs"); CHECK(std::count(r.begin(), r.end(), ',') == 7); CHECK(s.fix->prop("Waits") == "11");
    // The longest text that can occur still fits
    s.fix->stats.finished = 0xFFFFFFFF; for (auto &v : s.fix->stats.recent) v = 0xFFFFFFFF;
    s.fix->publish(); r = s.fix->prop("RecentWaitsMs"); CHECK(std::count(r.begin(), r.end(), ',') == 7); CHECK(r.size() == 8 * 10 + 7 * 2);
    s.stopFix(); { std::lock_guard<std::mutex> n(mock::notifyLock); mock::services.clear(); } bt->release();
}

// Everything at once: two controllers dropping and returning on their own threads, late timers, waiters, a shutdown
// or a stop in the middle. After it, nothing may be busy, leaked or stuck.
static void stress(int rounds) {
    mock::chaos = true;
    for (int r = 0; r < rounds; r++) {
        System s; CHECK(s.startFix());
        Usb *a = new Usb(s.root, 0x8087, 0xE0), *b = new Usb(s.root, 0x8087, 0xE0), *c = new Usb(s.root, 0x3277, 0xEF);
        std::atomic<bool> go {true};
        auto flap = [&](Usb *d, unsigned seed) { while (go) { plug(s, d); seed = seed * 69069 + 1; sleepMs(seed % 40); unplug(s, d); sleepMs((seed >> 8) % ((seed >> 20) % 16 ? 60 : 6500)); } };
        std::vector<std::thread> t;
        t.emplace_back(flap, a, r * 3 + 1); t.emplace_back(flap, b, r * 3 + 2); t.emplace_back(flap, c, r * 3 + 3);
        t.emplace_back([&] { while (go) { mock::stealCalls = !mock::stealCalls; std::this_thread::sleep_for(microseconds(70)); } mock::stealCalls = false; });
        t.emplace_back([&] { while (go) { s.root->waitQuiet(200); s.fix->publish(); std::this_thread::yield(); } });
        sleepMs(1500 + r % 7 * 900);
        if (r % 3 == 0) mock::power(kIOMessageSystemWillPowerOff);
        if (r % 3 == 1) s.stopFix();        // with everything still running
        sleepMs(300); go = false;
        for (auto &x : t) x.join();
        if (r % 3 == 2) CHECK(s.root->waitQuiet(8000));     // left alone, the limit clears it
        if (r % 3 != 1) s.stopFix();
        drainTimers();
        CHECK(s.root->busyState() == 0); CHECK(s.fix->busyState() == 0); CHECK(s.fix->refCount() == 1);
        { std::lock_guard<std::mutex> n(mock::notifyLock); mock::services.clear(); }
        a->release(); b->release(); c->release();
        if (failures || mock::errors) break;
    }
    mock::chaos = false;
}

int main(int argc, char **argv) {
    int rounds = argc > 1 ? atoi(argv[1]) : 60;
    std::thread timers(mock::timerThread);
    std::atomic<bool> finished {false};
    // A deadlock shows as a test that never ends
    std::thread watchdog([&] { for (int i = 0; i < 5400 && !finished; i++) std::this_thread::sleep_for(milliseconds(100)); if (!finished) { fprintf(stderr, "DEADLOCK: a test never finished\n"); _Exit(3); } });
#define RUN(f) do { int f0 = failures + mock::errors; f; printf("%s  %s\n", failures + mock::errors == f0 ? "ok    " : "FAILED", #f); fflush(stdout); } while (0)
    RUN(wake_controller_returns()); RUN(controller_never_returns()); RUN(other_devices_are_ignored());
    RUN(flapping_keeps_one_deadline()); RUN(late_timer_spares_the_next_wait()); RUN(shutdown_ends_and_blocks_waits());
    RUN(stop_during_a_wait()); RUN(handler_running_during_stop());
    RUN(off_switch_and_failed_starts()); RUN(diagnostics()); RUN(stress(rounds));
    drainTimers(); finished = true; mock::stopTimers = true; timers.join(); watchdog.join();
    CHECK(mock::liveObjects == 0); CHECK(mock::liveLocks == 0); CHECK(mock::liveCalls == 0); CHECK(mock::notifiers.empty());
    int bad = failures + mock::errors;
    printf(bad ? "\n%d problem(s)\n" : "\nAll tests passed\n", bad);
    return bad ? 1 : 0;
}
