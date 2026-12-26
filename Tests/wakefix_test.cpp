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

static std::atomic<uint64_t> nextId {100};
struct Usb : IOUSBHostDevice {
    Usb(IOService *root, uint32_t vendor, uint32_t cls_) { parent = root; cls = "IOUSBHostDevice"; numbers["idVendor"] = vendor; numbers["bDeviceClass"] = cls_; }
};
// As the USB stack does it: with its gate held, on the caller's thread
static void unplug(System &s, Usb *d) {
    std::lock_guard<std::recursive_mutex> g(s.usbGate);
    { std::lock_guard<std::mutex> n(mock::notifyLock); mock::services.remove(d); mock::published.remove(d); }
    d->inactive = true;
    d->adjustBusy(1);
    mock::deliver(gIOTerminatedNotification, d);
    d->adjustBusy(-1);
}
// As doServiceMatch() does it: busy while drivers start, then "matched", then not busy
static void plug(System &s, Usb *d, uint64_t firmwareMs = 0) {
    (void)s;
    d->entryId = ++nextId; d->inactive = false;     // a new instance in reality
    d->adjustBusy(1);
    { std::lock_guard<std::mutex> n(mock::notifyLock); mock::published.push_back(d); }
    mock::deliver(gIOFirstPublishNotification, d);
    if (firmwareMs) sleepMs(firmwareMs);
    { std::lock_guard<std::mutex> n(mock::notifyLock); mock::published.remove(d); mock::services.push_back(d); }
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
        CHECK(s.root->quietWithin(60000));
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
    CHECK(!s.root->quietWithin(4000));
    CHECK(s.root->quietWithin(60000));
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
    CHECK(s.root->quietWithin(60000));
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
    CHECK(s.root->quietWithin(60000));        // and it still has a timer of its own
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

// The count must be up before anybody can see a wait and end it: a -1 that comes first is lost
static std::atomic<int> raisedLate;
static void busy_is_raised_before_the_wait_exists() {
    System s; CHECK(s.startFix());
    Usb *bt = new Usb(s.root, 0x8087, 0xE0); plug(s, bt);
    pausedFix = s.fix; raisedLate = -1;
    mock::afterBusy = [](IOService *who, SInt32 delta) {
        if (who == pausedFix && delta > 0) raisedLate = static_cast<IntelBTWakeFix *>(who)->waiting; };
    unplug(s, bt); mock::afterBusy = nullptr;
    CHECK(raisedLate == 0); CHECK(s.fix->waiting);
    s.stopFix(); bt->release();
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
        sleepMs(60); mock::spawn(++simPid, "bluetoothd"); simRoot->quietWithin(60000);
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
    // [reset thread], 2 locks, timer, power, dictionary, [first published], matched, terminated.
    // The kext works without the two in brackets.
    for (int reenum = 0; reenum < 2; reenum++) {
        mock::bootArgNoReenum = !reenum;
        int seen = 5 + reenum;
        for (int n = 0; n < 8 + reenum; n++) {
            bool optional = n == seen || (reenum && n == 0);
            System s; mock::failAlloc = n; bool started = s.startFix(); mock::failAlloc = -1;
            CHECK(started == optional);
            if (started) { CHECK(s.fix->resetAllowed == (reenum && n != 0)); s.stopFix(); }
            CHECK(mock::notifiers.empty()); CHECK(s.root->busyState() == 0); CHECK(s.fix->refCount() == 1);
        }
        System s; mock::failAlloc = 8 + reenum; CHECK(s.startFix()); mock::failAlloc = -1; s.stopFix();
    }
    mock::bootArgNoReenum = true;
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

// --- the re-enumeration after a fresh firmware load ---

static const uint64_t kFresh = 1250;    // ms, as measured on a boot
// The port: a reset takes the device away and brings it back in a thread of its own
struct Port {
    System &s; Usb *bt; std::vector<std::thread> t; uint64_t again = 0; bool back = true; std::atomic<bool> gone {false};
    Port(System &sys, Usb *d) : s(sys), bt(d) {
        bt->onReset = [this]() -> IOReturn {
            t.emplace_back([this] { sleepMs(20); unplug(s, bt); gone = true; if (back) { sleepMs(280); plug(s, bt, again); } });
            return kIOReturnSuccess; };
    }
    void join() { for (auto &x : t) x.join(); t.clear(); }
    ~Port() { join(); bt->onReset = nullptr; }
};
// Without a boot-arg, as it is for everybody
struct Reenum { Reenum() { mock::bootArgNoReenum = false; } ~Reenum() { mock::bootArgNoReenum = true; mock::holdEntered = false; } };
template <typename F> static bool until(F f) { for (int i = 0; i < 40000; i++) { if (f()) return true; std::this_thread::sleep_for(microseconds(50)); } return false; }
// The values are written one after the other: having the lock means that all of them are there
static bool decided(System &s, const char *what) {
    bool yes = until([&] { return s.fix->prop("Reenum") == what; });
    IOLockLock(s.fix->publishLock); IOLockUnlock(s.fix->publishLock);
    return yes;
}

static std::string tryText(System &s, int n) { return s.fix->prop(n == 1 ? "ReenumTry1" : "ReenumTry2"); }
static int tryMs(System &s, int n) { return atoi(tryText(s, n).c_str()); }
static bool tryIs(System &s, int n, const char *rest) { std::string t = tryText(s, n); size_t i = t.find(" ms: "); return i != std::string::npos && t.substr(i + 5) == rest; }

static void reset_once_after_a_fresh_load() {
    Reenum on; System s; CHECK(s.startFix()); CHECK(s.fix->prop("Reenum") == "waiting for a controller"); CHECK(s.fix->prop("ReenumTry1") == "");
    Usb *bt = new Usb(s.root, 0x8087, 0xE0);
    { Port p(s, bt); int quiet = mock::quietMoments;
      // A bluetoothd that looks while all this goes on
      bool found = false; uint64_t firstId = 0;
      std::thread bluetoothd([&] { sleepMs(100); CHECK(s.root->quietWithin(60000)); std::lock_guard<std::mutex> n(mock::notifyLock); found = !mock::services.empty(); });
      plug(s, bt, kFresh); firstId = bt->entryId;
      bluetoothd.join(); CHECK(found); CHECK(decided(s, "done")); p.join();
      CHECK(bt->entryId != firstId); CHECK(bt->resets == 1);
      CHECK(mock::quietMoments == quiet + 1);           // no quiet moment between the two detections
      CHECK(s.root->busyState() == 0);
      CHECK(s.fix->prop("ReenumCount") == "1"); CHECK(tryIs(s, 1, "0x00000000, busy 0, open no, power 2")); CHECK(tryMs(s, 1) >= 250); CHECK(tryMs(s, 1) < 2000); CHECK(s.fix->prop("ReenumTry2") == "none"); CHECK(s.fix->prop("ReenumOpenedDevice") == "yes"); CHECK(bt->owner == nullptr); CHECK(s.fix->prop("ReenumControllerBack") == "yes");
      CHECK(atoi(s.fix->prop("ReenumLoadMsBefore").c_str()) >= 1250); CHECK(atoi(s.fix->prop("ReenumLoadMsAfter").c_str()) < 1000);
      CHECK(s.fix->prop("ReenumRemoteWakeBefore") == "yes"); CHECK(s.fix->prop("ReenumRemoteWakeAfter") == "yes");
      CHECK(s.fix->prop("EndedControllerBack") == "1"); CHECK(s.fix->prop("EndedTimeLimit") == "0");
      // Later wakes, with and without a firmware load: never again
      for (int i = 0; i < 3; i++) { slept(); unplug(s, bt); plug(s, bt, i == 1 ? kFresh : 0); }
      drainTimers(); CHECK(bt->resets == 1); CHECK(s.fix->prop("Reenum") == "done"); CHECK(s.root->busyState() == 0); CHECK(s.fix->refCount() == 1); }
    finish(s); bt->release();
}

static void firmware_lost_by_the_reset() {
    Reenum on; System s; CHECK(s.startFix()); Usb *bt = new Usb(s.root, 0x8087, 0xE0); bt->config.bmAttributes = 0x80;
    { Port p(s, bt); p.again = kFresh; plug(s, bt, kFresh); CHECK(decided(s, "done")); p.join(); drainTimers();
      CHECK(bt->resets == 1); CHECK(atoi(s.fix->prop("ReenumLoadMsAfter").c_str()) >= 1250); CHECK(s.root->busyState() == 0); CHECK(s.fix->prop("ReenumRemoteWakeAfter") == "no"); }
    finish(s); bt->release();
}

static void no_reset_when_switched_off() {
    System s; CHECK(s.startFix()); Usb *bt = new Usb(s.root, 0x8087, 0xE0);
    { Port p(s, bt); CHECK(s.fix->prop("LoadMs") == "unknown"); plug(s, bt, kFresh); drainTimers(); CHECK(bt->resets == 0); CHECK(s.fix->prop("Waits") == "0");
      CHECK(s.fix->prop("Reenum") == "off (-ibtnoreenum)"); CHECK(atoi(s.fix->prop("LoadMs").c_str()) >= 1250); CHECK(s.fix->prop("ReenumTry1") == ""); }
    CHECK(s.root->busyState() == 0); finish(s); bt->release();
}

static void no_reset_when_not_needed() {
    Reenum on; System s; CHECK(s.startFix()); mock::spawn(166, "bluetoothd"); Usb *bt = new Usb(s.root, 0x8087, 0xE0), *cam = new Usb(s.root, 0x3277, 0xEF);
    { Port p(s, bt), q(s, cam);
      plug(s, cam, kFresh); drainTimers(); CHECK(cam->resets == 0); CHECK(s.fix->prop("Reenum") == "waiting for a controller");
      plug(s, bt); CHECK(s.fix->prop("Reenum") == "not needed: firmware was already running"); CHECK(s.root->busyState() == 0); unplug(s, bt);
      bt->firmware = false; plug(s, bt, kFresh); CHECK(s.fix->prop("Reenum") == "skipped: firmware did not load"); CHECK(s.root->busyState() == 0); unplug(s, bt);
      drainTimers(); CHECK(bt->resets == 0);
      mock::power(kIOMessageSystemWillRestart); bt->firmware = true; plug(s, bt, kFresh); CHECK(s.fix->prop("Reenum") == "skipped: shutting down"); drainTimers(); CHECK(bt->resets == 0); CHECK(s.root->busyState() == 0); }
    finish(s); bt->release(); cam->release();
}

static void load_time_belongs_to_the_controller() {
    Reenum on; System s; CHECK(s.startFix()); Usb *bt = new Usb(s.root, 0x8087, 0xE0), *cam = new Usb(s.root, 0x3277, 0xEF);
    { Port p(s, bt);
      // The camera has been there for long, and the controller is quick
      plug(s, cam); sleepMs(2000); plug(s, bt); CHECK(s.fix->prop("Reenum") == "not needed: firmware was already running");
      // IOKit reports the same controller once more, much later: that is no load time
      sleepMs(2000); mock::deliver(gIOMatchedNotification, bt); drainTimers();
      CHECK(bt->resets == 0); CHECK(s.fix->prop("LoadMs") == "unknown"); CHECK(s.fix->prop("Reenum") == "skipped: load time unknown");
      unplug(s, cam); unplug(s, bt);
      // The camera appears towards the end of a firmware load
      std::thread boot([&] { plug(s, bt, 3000); }); sleepMs(2800); plug(s, cam); boot.join();
      CHECK(decided(s, "done")); p.join(); CHECK(bt->resets == 1); CHECK(atoi(s.fix->prop("ReenumLoadMsBefore").c_str()) >= 3000); drainTimers(); }
    finish(s); bt->release(); cam->release();
}

static void no_reset_of_a_controller_in_use() {
    Reenum on; System s; CHECK(s.startFix()); mock::spawn(166, "bluetoothd"); Bt *bt = new Bt(s.root, 166, true);
    { Port p(s, bt); plug(s, bt, kFresh); CHECK(decided(s, "skipped: bluetoothd already uses the controller")); CHECK(until([&] { return s.root->busyState() == 0; }));
      drainTimers(); CHECK(bt->resets == 0); CHECK(s.fix->prop("LastResult") == "ended, no reset"); CHECK(s.fix->prop("EndedNoReset") == "1"); CHECK(s.fix->prop("EndedShutdown") == "0"); CHECK(s.fix->prop("ReenumTry1") == "none"); CHECK(s.fix->prop("ReenumCount") == "0"); CHECK(kills() == 0); CHECK(s.fix->refCount() == 1);
      // The one attempt is used up by that
      bt->if0->owner = bt->if1->owner = nullptr; unplug(s, bt); plug(s, bt, kFresh); drainTimers(); CHECK(bt->resets == 0); }
    finish(s); bt->release();
}

static void failed_reset_changes_nothing() {
    Reenum on; System s; CHECK(s.startFix()); Usb *bt = new Usb(s.root, 0x8087, 0xE0); bt->hasConfig = false;
    plug(s, bt, kFresh); CHECK(decided(s, "failed")); CHECK(until([&] { return s.root->busyState() == 0; })); drainTimers();
    CHECK(bt->resets == 1); CHECK(tryIs(s, 1, "0xe00002ed, busy 0, open no, power 2")); CHECK(s.fix->prop("ReenumTry2") == "none"); CHECK(s.fix->prop("EndedNoReset") == "1"); CHECK(s.fix->prop("ReenumCount") == "0"); CHECK(s.fix->prop("ReenumControllerBack") == "no"); CHECK(s.fix->prop("ReenumRemoteWakeBefore") == "unknown");
    CHECK(atoi(s.fix->prop("LastWaitMs").c_str()) < 4000);
    unplug(s, bt); CHECK(s.root->busyState() == 1); plug(s, bt, kFresh); drainTimers(); CHECK(bt->resets == 1); CHECK(s.root->busyState() == 0); CHECK(s.fix->prop("ReenumControllerBack") == "no");
    finish(s); bt->release();
}

static void device_open_elsewhere() {
    Reenum on;
    // Leave it to whoever has it. Asked twice, never reset.
    { System s; CHECK(s.startFix()); Usb *bt = new Usb(s.root, 0x8087, 0xE0); IOService other; bt->owner = &other;
      { Port p(s, bt); plug(s, bt, kFresh); CHECK(decided(s, "failed: something else has the device open")); CHECK(until([&] { return s.root->busyState() == 0; })); CHECK(bt->owner == &other); CHECK(bt->resets == 0);
      CHECK(s.fix->prop("ReenumOpenedDevice") == "no"); CHECK(tryIs(s, 1, "0xe00002c5, busy 0, open yes, power 2")); CHECK(tryIs(s, 2, "0xe00002c5, busy 0, open yes, power 2")); CHECK(s.fix->prop("ReenumCount") == "0"); CHECK(s.fix->prop("EndedNoReset") == "1");
      drainTimers(); unplug(s, bt); plug(s, bt); CHECK(s.fix->prop("ReenumControllerBack") == "no"); bt->owner = nullptr; finish(s); }
      bt->release(); }
    // It is closed in time for the second try
    { System s; CHECK(s.startFix()); Usb *bt = new Usb(s.root, 0x8087, 0xE0); IOService other; bt->owner = &other;
      { Port p(s, bt); plug(s, bt, kFresh); CHECK(until([&] { IOLockLock(s.fix->stateLock); bool one = s.fix->stats.tryCount == 1; IOLockUnlock(s.fix->stateLock); return one; })); { std::lock_guard<std::recursive_mutex> g(bt->arbitration); bt->owner = nullptr; }
        CHECK(decided(s, "done")); p.join(); drainTimers(); CHECK(bt->resets == 1); CHECK(bt->owner == nullptr); CHECK(tryIs(s, 2, "0x00000000, busy 0, open no, power 2")); CHECK(s.fix->prop("ReenumOpenedDevice") == "yes"); CHECK(s.root->busyState() == 0); }
      finish(s); bt->release(); }
    // Another error: closed again all the same
    { System s; CHECK(s.startFix()); Usb *bt = new Usb(s.root, 0x8087, 0xE0); bt->onReset = [] { return kIOReturnNotResponding; };
      plug(s, bt, kFresh); CHECK(decided(s, "failed")); drainTimers(); CHECK(bt->resets == 1); CHECK(bt->owner == nullptr); CHECK(s.root->busyState() == 0); bt->onReset = nullptr; finish(s); bt->release(); }
}

// The device already existed when the kext started
static void controller_older_than_the_kext() {
    Reenum on; Usb *bt;
    { System s; bt = new Usb(s.root, 0x8087, 0xE0); plug(s, bt, kFresh); CHECK(s.startFix()); drainTimers();
      CHECK(bt->resets == 0); CHECK(s.fix->prop("Reenum") == "skipped: load time unknown"); CHECK(s.fix->prop("LoadMs") == "unknown"); CHECK(s.root->busyState() == 0); finish(s); bt->release(); }
    for (int late = 0; late < 2; late++) {      // the kext starts early or late during the firmware load
        System s; bt = new Usb(s.root, 0x8087, 0xE0);
        { Port p(s, bt); std::thread boot([&] { plug(s, bt, late ? 3000 : 4000); });
          if (late) { until([&] { std::lock_guard<std::mutex> n(mock::notifyLock); return !mock::published.empty(); }); sleepMs(2900); } else sleepMs(100);
          CHECK(s.startFix()); boot.join();
          if (late) { drainTimers(); CHECK(bt->resets == 0); CHECK(s.fix->prop("Reenum") == "skipped: load time unknown"); }
          else { CHECK(decided(s, "done")); p.join(); CHECK(bt->resets == 1); CHECK(atoi(s.fix->prop("ReenumLoadMsBefore").c_str()) >= 500); }
          drainTimers(); CHECK(s.root->busyState() == 0); }
        finish(s); bt->release();
    }
}

static void controller_lost_by_the_reset() {
    Reenum on; System s; CHECK(s.startFix()); Usb *bt = new Usb(s.root, 0x8087, 0xE0);
    { Port p(s, bt); p.back = false; plug(s, bt, kFresh); CHECK(decided(s, "done")); p.join();
      CHECK(s.root->busyState() == 1); CHECK(s.root->quietWithin(60000)); drainTimers();      // the usual limit
      CHECK(s.fix->prop("EndedTimeLimit") == "1"); CHECK(s.fix->prop("ReenumControllerBack") == "no"); CHECK(s.fix->refCount() == 1); }
    finish(s); bt->release();
}

// reset() hangs: the limit still holds, and neither a shutdown nor stop() waits for it
static void reset_that_hangs() {
    Reenum on; System s; CHECK(s.startFix()); Usb *bt = new Usb(s.root, 0x8087, 0xE0); std::atomic<bool> hang {true}, in {false};
    bt->onReset = [&]() -> IOReturn { in = true; while (hang) std::this_thread::sleep_for(microseconds(50)); return kIOReturnAborted; };
    plug(s, bt, kFresh); CHECK(until([&] { return in.load(); })); CHECK(s.root->busyState() == 1);
    CHECK(s.root->quietWithin(60000)); CHECK(until([&] { return s.fix->prop("EndedTimeLimit") == "1"; }));
    unplug(s, bt); plug(s, bt); CHECK(s.root->busyState() == 0);       // and wakes still work
    mock::power(kIOMessageSystemWillPowerOff); s.stopFix(); CHECK(s.fix->refCount() == 2);
    hang = false; drainTimers(); CHECK(s.fix->refCount() == 1); CHECK(s.root->busyState() == 0);
    bt->onReset = nullptr; { std::lock_guard<std::mutex> n(mock::notifyLock); mock::services.clear(); } bt->release();
}

// What 0.3.0 ran into: the reset is refused while IOKit is busy with the device
static void waits_until_iokit_is_done() {
    Reenum on; System s; CHECK(s.startFix()); Usb *bt = new Usb(s.root, 0x8087, 0xE0);
    { Port p(s, bt); std::atomic<bool> up {false};
      std::thread slow([&] { until([&] { return up.load(); }); sleepMs(1000); bt->adjustBusy(-1); });      // an interface still loading
      bt->adjustBusy(1); std::thread boot([&] { plug(s, bt, kFresh); up = true; }); boot.join(); slow.join();
      CHECK(decided(s, "done")); p.join(); CHECK(bt->resets == 1); CHECK(tryMs(s, 1) >= 1200); CHECK(tryIs(s, 1, "0x00000000, busy 0, open no, power 2")); drainTimers(); CHECK(s.root->busyState() == 0); }
    finish(s); bt->release();
}

static void device_that_stays_busy() {
    Reenum on; System s; CHECK(s.startFix()); Usb *bt = new Usb(s.root, 0x8087, 0xE0); bt->power = 1;
    { Port p(s, bt); bt->adjustBusy(1); plug(s, bt, kFresh); CHECK(decided(s, "failed")); CHECK(bt->resets == 2); drainTimers();
      CHECK(tryMs(s, 1) >= 2250); CHECK(tryIs(s, 1, "0xe00002d8, busy 1, open no, power 1")); CHECK(tryIs(s, 2, "0xe00002d8, busy 1, open no, power 1"));
      CHECK(s.fix->busyState() == 0); CHECK(s.fix->prop("EndedNoReset") == "1"); CHECK(s.fix->prop("EndedTimeLimit") == "0"); CHECK(bt->owner == nullptr);
      bt->adjustBusy(-1); }
    CHECK(s.root->busyState() == 0); finish(s); bt->release();
}

static void one_second_try_when_not_ready() {
    Reenum on;
    { System s; CHECK(s.startFix()); Usb *bt = new Usb(s.root, 0x8087, 0xE0);
      { Port p(s, bt); auto normal = bt->onReset; bt->onReset = [&, normal]() -> IOReturn { return bt->resets == 1 ? kIOReturnNotReady : normal(); }; int quiet = mock::quietMoments;
        plug(s, bt, kFresh); CHECK(decided(s, "done")); p.join(); drainTimers();
        CHECK(bt->resets == 2); CHECK(mock::quietMoments == quiet + 1);        // bluetoothd was held back all the time
        CHECK(tryIs(s, 1, "0xe00002d8, busy 0, open no, power 2")); CHECK(tryIs(s, 2, "0x00000000, busy 0, open no, power 2")); CHECK(tryMs(s, 2) >= tryMs(s, 1) + 2000);
        CHECK(s.fix->prop("ReenumCount") == "1"); CHECK(s.fix->prop("ReenumOpenedDevice") == "yes"); CHECK(s.fix->prop("ReenumControllerBack") == "yes"); CHECK(bt->owner == nullptr);
        CHECK(s.fix->prop("EndedControllerBack") == "1"); CHECK(s.fix->prop("EndedTimeLimit") == "0"); CHECK(s.fix->refCount() == 1);
        unplug(s, bt); plug(s, bt, kFresh); drainTimers(); CHECK(bt->resets == 2); }
      finish(s); bt->release(); }
    { System s; CHECK(s.startFix()); Usb *bt = new Usb(s.root, 0x8087, 0xE0); bt->onReset = [] { return kIOReturnNotReady; };
      plug(s, bt, kFresh); CHECK(decided(s, "failed")); drainTimers(); CHECK(bt->resets == 2); CHECK(s.root->busyState() == 0); CHECK(bt->owner == nullptr); CHECK(s.fix->prop("ReenumCount") == "0");
      // Never a third one, and a later return doesn't count as one after a reset
      for (int i = 0; i < 3; i++) { slept(); unplug(s, bt); plug(s, bt, kFresh); } drainTimers(); CHECK(bt->resets == 2); CHECK(s.fix->prop("ReenumControllerBack") == "no");
      bt->onReset = nullptr; finish(s); bt->release(); }
}

// Things that happen in the two seconds before the second try
static void changes_before_the_second_try() {
    Reenum on; const char *expected[] = {"skipped: shutting down", "skipped: shutting down", "skipped: controller is gone", "skipped: bluetoothd already uses the controller", "failed: something else has the device open", "skipped: took too long"};
    for (int what = 0; what < 6; what++) {
        System s; CHECK(s.startFix()); mock::spawn(166, "bluetoothd"); Bt *bt = new Bt(s.root, 166, false); bt->owner = nullptr; IOService other;
        bt->onReset = [] { return kIOReturnNotReady; };
        plug(s, bt, kFresh); CHECK(until([&] { return bt->resets == 1; })); sleepMs(300);
        if (what == 0) mock::power(kIOMessageSystemWillRestart);
        if (what == 1) s.stopFix();
        if (what == 2) { unplug(s, bt); }
        if (what == 3) { std::lock_guard<std::recursive_mutex> g(bt->if0->arbitration); bt->if0->owner = bt->uc0; }
        if (what == 4) { std::lock_guard<std::recursive_mutex> g(bt->arbitration); bt->owner = &other; }
        if (what == 5) s.fix->endWait(IntelBTWakeFix::kDeviceBack);
        CHECK(decided(s, expected[what])); sleepMs(100); CHECK(bt->resets == 1); CHECK(s.root->busyState() == (what == 2 ? 1u : 0u)); CHECK(bt->owner == (what == 4 ? &other : nullptr));
        if (what == 2) { plug(s, bt); CHECK(s.fix->prop("ReenumControllerBack") == "no"); }
        drainTimers(); CHECK(s.root->busyState() == 0); CHECK(s.fix->refCount() == 1); if (what == 4) CHECK(tryIs(s, 2, "0xe00002c5, busy 0, open yes, power 2")); else CHECK(s.fix->prop("ReenumTry2") == "none");
        bt->owner = nullptr; bt->onReset = nullptr;
        if (what == 1) { { std::lock_guard<std::mutex> n(mock::notifyLock); mock::services.clear(); } mock::clearProcs(); } else finish(s);
        bt->release();
    }
}

// Things that happen between the decision and the reset thread
static void changes_before_the_reset_thread_runs() {
    Reenum on;
    for (int what = 0; what < 3; what++) {
        System s; CHECK(s.startFix()); Usb *bt = new Usb(s.root, 0x8087, 0xE0);
        { Port p(s, bt); mock::holdEntered = true; plug(s, bt, kFresh); CHECK(s.root->busyState() == 1); CHECK(s.fix->prop("Reenum") == "started"); CHECK(s.fix->refCount() == 3);     // + timer, + reset thread
          if (what == 0) mock::power(kIOMessageSystemWillRestart);
          if (what == 1) s.stopFix();
          if (what == 2) unplug(s, bt);
          mock::holdEntered = false;
          CHECK(decided(s, what == 2 ? "skipped: controller is gone" : "skipped: shutting down"));
          sleepMs(500); CHECK(bt->resets == 0); CHECK(s.root->busyState() == (what == 2 ? 1u : 0u));
          if (what == 2) { plug(s, bt); CHECK(s.fix->prop("ReenumControllerBack") == "no"); }
          drainTimers(); CHECK(s.root->busyState() == 0); CHECK(s.fix->refCount() == 1); }
        if (what == 1) { std::lock_guard<std::mutex> n(mock::notifyLock); mock::services.clear(); } else finish(s);
        bt->release();
    }
}

// bluetoothd opens the controller just before the reset takes it away, and gets stuck
static void user_that_slips_in_is_restarted() {
    Reenum on; System s; mock::asleep = 0; CHECK(s.startFix()); mock::spawn(166, "bluetoothd"); Bt *bt = new Bt(s.root, 166, false); bt->owner = nullptr;
    { Port p(s, bt); auto normal = bt->onReset; bt->onReset = [&, normal] { { std::lock_guard<std::recursive_mutex> g(bt->if0->arbitration); bt->if0->owner = bt->uc0; } return normal(); };
      plug(s, bt, kFresh); CHECK(decided(s, "done")); p.join(); CHECK(kills() == 1); CHECK(s.fix->prop("LastRestartCheck") == "restarted");
      mock::spawn(167, "bluetoothd"); bt->uc0->creator = "pid 167, bluetoothd"; dropAndReturn(s, bt); CHECK(kills() == 1);     // no licence for more
      drainTimers(); }
    finish(s); bt->release();
}

// Boots with everything random: firmware or not, reset works, fails, loses the device or blocks; drops in between;
// a shutdown or stop at any time
static void reset_stress(int rounds) {
    Reenum on; mock::chaos = true; int done = 0, before = failures + mock::errors;
    for (int r = 0; r < rounds; r++) {
        unsigned seed = r * 2654435761u; auto rnd = [&](unsigned n) { seed = seed * 69069 + 1; return (seed >> 12) % n; };
        System s; CHECK(s.startFix()); mock::spawn(166, "bluetoothd"); mock::asleep = 0;
        IOService holder; Bt *bt = new Bt(s.root, 166, rnd(5) == 0);
        std::atomic<int> cmds {0}; std::atomic<bool> go {true}; unsigned mode = rnd(8), first = rnd(4) ? kFresh : 0, end = rnd(3), when = rnd(3000); bool sync = rnd(2), drop = rnd(3) == 0; bt->owner = mode == 4 ? &holder : nullptr;
        // The port's work loop: everything that happens to the device happens here, one after the other
        std::thread port([&] {
            plug(s, bt, first); bool here = true;
            if (drop) { sleepMs(30); unplug(s, bt); sleepMs(100); plug(s, bt, 0); }
            while (go || cmds) { if (cmds) { unplug(s, bt); here = false; cmds--; if (mode != 1) { sleepMs(250); plug(s, bt, mode == 2 ? kFresh : 0); here = true; } } else std::this_thread::sleep_for(microseconds(40)); }
            if (here) unplug(s, bt);
        });
        bt->onReset = [&]() -> IOReturn {
            if (mode == 3) return kIOReturnNotResponding;
            if (!bt->isOpen(s.fix)) mock::error("reset without the device open");
            if (mode == 5) sleepMs(600);
            if (mode == 6) return kIOReturnNotReady;
            if (mode == 7 && bt->resets == 1) return kIOReturnNotReady;
            cmds++; if (sync) until([&] { return cmds == 0; });
            return kIOReturnSuccess; };
        std::thread other([&] { while (go) { s.root->quietWithin(100); s.fix->publish(); std::this_thread::yield(); } });
        if (rnd(2)) when += 2000;
        sleepMs(when); if (end == 0) mock::power(kIOMessageSystemWillPowerOff); if (end == 1) s.stopFix();
        sleepMs(2500); drainTimers(); go = false; port.join(); other.join();
        if (end == 2) CHECK(s.root->quietWithin(9000));
        if (end != 1) s.stopFix();
        drainTimers(); CHECK(bt->resets <= 2); CHECK(s.fix->stats.reenums <= 1); done += s.fix->stats.reenums;
        CHECK(s.root->busyState() == 0); CHECK(s.fix->busyState() == 0); CHECK(s.fix->refCount() == 1); CHECK(bt->owner != s.fix); CHECK(bt->refCount() == 1);
        CHECK(bt->owner == (mode == 4 ? &holder : nullptr)); bt->owner = nullptr; bt->onReset = nullptr; { std::lock_guard<std::mutex> n(mock::notifyLock); mock::services.clear(); } mock::clearProcs(); CHECK(mock::procRefs == 0); bt->release();
        if (failures + mock::errors != before) { fprintf(stderr, "    round %d mode %u end %u\n", r, mode, end); break; }
    }
    mock::chaos = false; CHECK(rounds < 20 || done > rounds / 10);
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
        t.emplace_back([&] { while (go) { s.root->quietWithin(200); slept(1000); s.fix->publish(); std::this_thread::yield(); } });
        sleepMs(1500 + r % 7 * 900);
        if (r % 3 == 0) mock::power(kIOMessageSystemWillPowerOff);
        if (r % 3 == 1) s.stopFix();        // with everything still running
        sleepMs(300); go = false;
        for (auto &x : t) x.join();
        if (r % 3 == 2) CHECK(s.root->quietWithin(8000));     // left alone, the limit clears it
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
    RUN(stop_during_a_wait()); RUN(handler_running_during_stop()); RUN(busy_is_raised_before_the_wait_exists());
    RUN(stuck_bluetoothd_is_restarted()); RUN(stuck_past_the_time_limit()); RUN(bluetoothd_that_quit_is_left_alone());
    RUN(bluetooth_off_is_left_alone()); RUN(one_restart_per_sleep()); RUN(second_drop_keeps_the_user()); RUN(old_user_is_forgotten());
    RUN(no_restart_when_switched_off_or_shutting_down()); RUN(both_failures_end_with_a_working_bluetoothd());
    RUN(off_switch_and_failed_starts()); RUN(diagnostics());
    RUN(reset_once_after_a_fresh_load()); RUN(firmware_lost_by_the_reset()); RUN(no_reset_when_switched_off()); RUN(no_reset_when_not_needed()); RUN(load_time_belongs_to_the_controller());
    RUN(no_reset_of_a_controller_in_use()); RUN(failed_reset_changes_nothing()); RUN(device_open_elsewhere()); RUN(controller_older_than_the_kext());
    RUN(waits_until_iokit_is_done()); RUN(device_that_stays_busy()); RUN(one_second_try_when_not_ready()); RUN(changes_before_the_second_try());
    RUN(controller_lost_by_the_reset()); RUN(reset_that_hangs()); RUN(changes_before_the_reset_thread_runs()); RUN(user_that_slips_in_is_restarted());
    RUN(reset_stress(rounds)); RUN(stress(rounds));
    drainTimers(); finished = true; mock::stopTimers = true; timers.join(); watchdog.join();
    CHECK(mock::liveObjects == 0); CHECK(mock::liveLocks == 0); CHECK(mock::liveCalls == 0); CHECK(mock::notifiers.empty());
    int bad = failures + mock::errors;
    printf(bad ? "\n%d problem(s)\n" : "\nAll tests passed\n", bad);
    return bad ? 1 : 0;
}
