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

// --- the bluetoothd that got stuck ---

static void slept(uint64_t ms = 60000) { mock::asleep += ms * 1000000; }
// A controller with its two interfaces, in use the way bluetoothd does it
struct Bt : Usb {
    IOService *if0, *if1, *uc0, *uc1, *ucDevice;
    Bt(IOService *root, int pid, bool on) : Usb(root, 0x8087, 0xE0) {
        std::string who = "pid " + std::to_string(pid) + ", bluetoothd";
        ucDevice = add(new IOService); ucDevice->cls = "AppleUSBHostDeviceUserClient"; ucDevice->creator = who; owner = ucDevice;
        if0 = add(new IOService); if0->cls = "IOUSBHostInterface"; uc0 = if0->add(new IOService); uc0->creator = who;
        if1 = add(new IOService); if1->cls = "IOUSBHostInterface"; uc1 = if1->add(new IOService); uc1->creator = who;
        if (on) { if0->owner = uc0; if1->owner = uc1; }
    }
};
static void dropAndReturn(System &s, Usb *d) { unplug(s, d); sleepMs(280); plug(s, d); }
static size_t kills() { std::lock_guard<std::mutex> g(mock::procLock); return mock::killed.size(); }
static void finish(System &s) { s.stopFix(); { std::lock_guard<std::mutex> n(mock::notifyLock); mock::services.clear(); } mock::clearProcs(); CHECK(mock::procRefs == 0); }

static void stuck_bluetoothd_is_restarted() {
    System s; CHECK(s.startFix()); mock::spawn(166, "bluetoothd"); slept();
    Bt *bt = new Bt(s.root, 166, true); plug(s, bt); CHECK(kills() == 0);
    unplug(s, bt); CHECK(kills() == 0);         // not before the controller is back
    plug(s, bt);
    CHECK(kills() == 1); CHECK(mock::killed[0] == 166);
    CHECK(s.fix->prop("Restarts") == "1"); CHECK(s.fix->prop("LastRestartCheck") == "restarted"); CHECK(s.root->busyState() == 0);
    finish(s); bt->release();
}

static void stuck_past_the_time_limit() {
    System s; CHECK(s.startFix()); mock::spawn(166, "bluetoothd"); slept();
    Bt *bt = new Bt(s.root, 166, true); plug(s, bt); unplug(s, bt);
    sleepMs(5500); drainTimers(); CHECK(s.root->busyState() == 0); CHECK(kills() == 0);
    plug(s, bt); CHECK(kills() == 1);
    finish(s); bt->release();
}

static void bluetoothd_that_quit_is_left_alone() {
    System s; CHECK(s.startFix()); slept();
    // It quit and launchd started another one
    mock::spawn(166, "bluetoothd"); Bt *bt = new Bt(s.root, 166, true); plug(s, bt); unplug(s, bt);
    mock::quit(166); mock::spawn(943, "bluetoothd"); plug(s, bt);
    CHECK(kills() == 0); CHECK(s.fix->prop("Restarts") == "0"); CHECK(s.fix->prop("LastRestartCheck") == "not needed: bluetoothd had quit");
    // The pid belongs to something else by now
    mock::spawn(166, "bluetoothd"); slept(); unplug(s, bt); mock::quit(166); mock::spawn(166, "bluetoothuserd"); plug(s, bt); CHECK(kills() == 0);
    // It is just quitting
    mock::quit(166); mock::spawn(166, "bluetoothd"); slept(); unplug(s, bt); { std::lock_guard<std::mutex> g(mock::procLock); mock::procs[166]->exiting = true; } plug(s, bt); CHECK(kills() == 0);
    finish(s); bt->release();
}

static void bluetooth_off_is_left_alone() {
    System s; CHECK(s.startFix()); mock::spawn(166, "bluetoothd"); slept();
    Bt *bt = new Bt(s.root, 166, false); plug(s, bt); dropAndReturn(s, bt);
    CHECK(kills() == 0); CHECK(s.fix->prop("LastRestartCheck") == "not needed: Bluetooth was off"); CHECK(s.fix->prop("EndedControllerBack") == "1");
    // Someone else's client, and labels that only look right
    const char *bad[] = {"pid 166, bluetoothuserd", "pid 166, bluetoothd2", "pid 166 bluetoothd", "pid , bluetoothd", "pid 0, bluetoothd", "bluetoothd", "pid -166, bluetoothd", "pid 1661661661661661, bluetoothd", "pid 166,", "pid "};
    bt->if0->owner = bt->uc0;
    for (auto *b : bad) { bt->uc0->creator = b; bt->uc1->creator = b; slept(); dropAndReturn(s, bt); CHECK(kills() == 0); }
    // A driver that holds the interface, as IntelBTIdle does with Bluetooth off
    bt->uc0->creator = ""; slept(); dropAndReturn(s, bt); CHECK(kills() == 0);
    // bluetoothd has something else below the controller open, but no Bluetooth interface
    bt->if0->owner = nullptr; IOService *other = bt->add(new IOService); other->cls = "SomethingElse"; IOService *ou = other->add(new IOService); ou->creator = "pid 166, bluetoothd"; other->owner = ou;
    slept(); dropAndReturn(s, bt); CHECK(kills() == 0);
    // An interface of a different device doesn't count
    Usb *cam = new Usb(s.root, 0x3277, 0xEF); IOService *ci = cam->add(new IOService); ci->cls = "IOUSBHostInterface"; IOService *cu = ci->add(new IOService); cu->creator = "pid 166, bluetoothd"; ci->owner = cu;
    slept(); plug(s, cam); dropAndReturn(s, cam); CHECK(kills() == 0);
    finish(s); bt->release(); cam->release();
}

static void one_restart_per_sleep() {
    System s; CHECK(s.startFix()); mock::spawn(166, "bluetoothd"); mock::asleep = 0;
    Bt *bt = new Bt(s.root, 166, true); plug(s, bt);
    dropAndReturn(s, bt); CHECK(kills() == 0);          // never slept: not a wake
    slept(); dropAndReturn(s, bt); CHECK(kills() == 1);
    for (int i = 0; i < 5; i++) {                       // the new one makes the controller drop again and again
        int pid = 1000 + i; mock::spawn(pid, "bluetoothd"); bt->uc0->creator = "pid " + std::to_string(pid) + ", bluetoothd"; dropAndReturn(s, bt);
    }
    CHECK(kills() == 1); CHECK(s.fix->prop("LastRestartCheck") == "skipped: no sleep since the last restart or boot");
    slept(); dropAndReturn(s, bt); CHECK(kills() == 2); CHECK(mock::killed[1] == 1004); CHECK(s.fix->prop("Restarts") == "2");
    finish(s); bt->release();
}

// A process noted at one drop must not be killed because of a later one, when Bluetooth is off
static void old_user_is_forgotten() {
    System s; CHECK(s.startFix()); mock::spawn(166, "bluetoothd"); mock::asleep = 0;
    Bt *bt = new Bt(s.root, 166, true); plug(s, bt); dropAndReturn(s, bt); CHECK(kills() == 0);     // skipped: no sleep
    bt->if0->owner = bt->if1->owner = nullptr;          // Bluetooth is switched off
    slept(); dropAndReturn(s, bt); CHECK(kills() == 0); CHECK(s.fix->prop("LastRestartCheck") == "not needed: Bluetooth was off");
    finish(s); bt->release();
}

static void second_drop_keeps_the_user() {
    System s; CHECK(s.startFix()); mock::spawn(166, "bluetoothd"); slept();
    Bt *bt = new Bt(s.root, 166, true), *fresh = new Bt(s.root, 166, false);
    plug(s, bt); unplug(s, bt); unplug(s, fresh); plug(s, fresh); CHECK(kills() == 1);
    plug(s, bt); CHECK(kills() == 1);                   // and it is used up
    finish(s); bt->release(); fresh->release();
}

static void no_restart_when_switched_off_or_shutting_down() {
    { System s; mock::bootArgNoKill = true; CHECK(s.startFix()); mock::bootArgNoKill = false; mock::spawn(166, "bluetoothd"); slept();
      Bt *bt = new Bt(s.root, 166, true); plug(s, bt); unplug(s, bt); CHECK(s.root->busyState() == 1); plug(s, bt);
      CHECK(kills() == 0); CHECK(s.fix->prop("EndedControllerBack") == "1"); CHECK(s.fix->prop("LastRestartCheck") == "off (-ibtwakenokill)"); finish(s); bt->release(); }
    { System s; CHECK(s.startFix()); mock::spawn(166, "bluetoothd"); slept(); Bt *bt = new Bt(s.root, 166, true); plug(s, bt); unplug(s, bt);
      mock::power(kIOMessageSystemWillPowerOff); plug(s, bt); CHECK(kills() == 0); finish(s); bt->release(); }
    // Out of memory during the search: no restart, and the wait still works
    for (int n = 0; n < 2; n++) { System s; CHECK(s.startFix()); mock::spawn(166, "bluetoothd"); slept(); Bt *bt = new Bt(s.root, 166, true); plug(s, bt);
      mock::failAlloc = n; unplug(s, bt); mock::failAlloc = -1; CHECK(s.root->busyState() == 1); plug(s, bt); CHECK(kills() == 0); CHECK(s.root->busyState() == 0); finish(s); bt->release(); }
}

// Both failures of the real wakes, with launchd in the loop: whatever the old bluetoothd does, a new one has to find
// the controller on its first look
static IOService *simRoot; static std::atomic<int> simFound, simMissed; static std::atomic<int> simPid;
static void newBluetoothd(int) {
    std::thread([] {
        sleepMs(60); mock::spawn(++simPid, "bluetoothd"); simRoot->waitQuiet(60000);
        std::lock_guard<std::mutex> n(mock::notifyLock); bool there = false;
        for (auto *d : mock::services) if (d->numbers["idVendor"] == 0x8087) there = true;
        (there ? simFound : simMissed)++;
    }).detach();
}
static void both_failures_end_with_a_working_bluetoothd() {
    for (int stuck = 0; stuck < 2; stuck++) {
        System s; CHECK(s.startFix()); simRoot = s.root; simFound = simMissed = 0; simPid = 942;
        mock::spawn(166, "bluetoothd"); mock::onKill = newBluetoothd; slept();
        Bt *bt = new Bt(s.root, 166, true); plug(s, bt); unplug(s, bt);
        if (!stuck) { sleepMs(3); mock::quit(166); newBluetoothd(0); }
        sleepMs(260); plug(s, bt, 30);
        for (int i = 0; i < 4000 && simFound + simMissed == 0; i++) std::this_thread::sleep_for(microseconds(100));
        CHECK(simFound == 1); CHECK(simMissed == 0); CHECK(kills() == (size_t)stuck);
        finish(s); bt->release();
    }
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
        mock::spawn(166, "bluetoothd"); mock::spawn(167, "bluetoothd");
        Usb *a = new Bt(s.root, 166, true), *b = new Bt(s.root, 167, true), *c = new Usb(s.root, 0x3277, 0xEF);
        std::atomic<bool> go {true};
        auto flap = [&](Usb *d, unsigned seed) { while (go) { plug(s, d); seed = seed * 69069 + 1; sleepMs(seed % 40); unplug(s, d); sleepMs((seed >> 8) % ((seed >> 20) % 16 ? 60 : 6500)); } };
        std::vector<std::thread> t;
        t.emplace_back(flap, a, r * 3 + 1); t.emplace_back(flap, b, r * 3 + 2); t.emplace_back(flap, c, r * 3 + 3);
        t.emplace_back([&] { while (go) { mock::stealCalls = !mock::stealCalls; std::this_thread::sleep_for(microseconds(70)); } mock::stealCalls = false; });
        t.emplace_back([&] { while (go) { s.root->waitQuiet(200); slept(1000); s.fix->publish(); std::this_thread::yield(); } });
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
        mock::clearProcs(); CHECK(mock::procRefs == 0);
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
    RUN(stuck_bluetoothd_is_restarted()); RUN(stuck_past_the_time_limit()); RUN(bluetoothd_that_quit_is_left_alone());
    RUN(bluetooth_off_is_left_alone()); RUN(one_restart_per_sleep()); RUN(second_drop_keeps_the_user()); RUN(old_user_is_forgotten());
    RUN(no_restart_when_switched_off_or_shutting_down()); RUN(both_failures_end_with_a_working_bluetoothd());
    RUN(off_switch_and_failed_starts()); RUN(diagnostics()); RUN(stress(rounds));
    drainTimers(); finished = true; mock::stopTimers = true; timers.join(); watchdog.join();
    CHECK(mock::liveObjects == 0); CHECK(mock::liveLocks == 0); CHECK(mock::liveCalls == 0); CHECK(mock::notifiers.empty());
    int bad = failures + mock::errors;
    printf(bad ? "\n%d problem(s)\n" : "\nAll tests passed\n", bad);
    return bad ? 1 : 0;
}
