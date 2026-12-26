//
//  IntelBTWakeFix.cpp
//  IntelBTWakeFix
//
//  The problem: on wake from S3 the USB ports lose power, so the Bluetooth
//  controller disappears and comes back about 0.3 s later. bluetoothd restarts
//  about 0.05 s after the controller disappears, looks for it too early, and
//  then waits 15-17 s for a controller only a real Mac has.
//
//  The fix: before bluetoothd looks for a controller it calls IOKitWaitQuiet(),
//  which returns once nothing in the IOKit registry is busy. This driver makes
//  itself busy when an Intel Bluetooth controller disappears, and stops when the
//  controller is back, or after kMaxWaitSeconds at the latest. An object's busy
//  state counts for everything above it in the registry, up to the root, and the
//  root is what IOKitWaitQuiet() watches.
//
//    1. "Terminated" notification of an Intel Bluetooth device: begin the wait.
//       IOKit delivers it before it closes the device's clients, so before
//       bluetoothd can notice that the controller is gone.
//    2. "Matched" notification of an Intel Bluetooth device: end the wait. IOKit
//       delivers it after the drivers for the device have started, and
//       IntelBluetoothFirmware uploads the firmware inside its start().
//    3. A one-shot timer ends the wait if the controller does not come back.
//    4. Shutdown and restart end a wait, and no new one begins.
//
//  The second problem: sometimes the old bluetoothd doesn't quit. It sees the
//  controller go and come back, but never opens it again. Bluetooth then looks on
//  and does nothing, for half a minute in the case we saw.
//
//    5. In step 1, the pid of the bluetoothd that has a Bluetooth interface of the
//       controller open is noted. With Bluetooth off nobody has, and nothing below
//       happens.
//    6. In step 2, if that very process still runs, it is killed. launchd starts a
//       new one at once, and that one finds the controller. At most once between
//       two sleeps, so this can never become a loop.
//
//  The third problem: a Bluetooth mouse can't end the first sleep after a boot. That
//  happens when macOS detected the controller before its firmware was loaded, and not
//  when the firmware was already running. A detection happens on every wake, so later
//  sleeps are fine.
//
//    7. Off unless -ibtreenum is set: if the drivers of the controller took
//       kFreshLoadMs or longer to start, the firmware was loaded just now. As soon as
//       IOKit is done with the device, it is reset once, which makes macOS detect it
//       again. If the USB family refuses that, it is asked one more time and then never
//       again until the next boot. The wait of step 1 begins before all this, so
//       bluetoothd keeps waiting until the controller is back.
//
//  Nothing is polled or patched, and no other driver is touched. Without -ibtreenum
//  the USB device is only looked at: registry properties and the open state.
//
//  Locking
//    - The notification handlers run in the thread that terminates or matches
//      the device, with no IOKit arbitration lock held, but possibly with a USB
//      work loop closed. They never wait for another thread's progress: they take
//      two leaf locks for a few instructions each, and call adjustBusy(), which
//      IOKit itself calls at the same points.
//    - adjustBusy() is never called with a lock of this driver held.
//    - adjustBusy(+1) always comes before the state change that allows anyone to
//      call the adjustBusy(-1) that belongs to it. IOKit drops a -1 that arrives
//      first, and the +1 would then stay for good.
//    - Step 5 asks a USB interface for its open state. That takes the interface's
//      arbitration lock for one comparison (IOUSBHostInterface doesn't override
//      handleIsOpen). IOKit takes the same lock in the same thread right after the
//      notification handlers, to terminate the interface.
//    - Step 6 only posts a signal. It doesn't wait for the process to quit.
//    - An armed or running timer owns a reference to this object, so nothing ever
//      has to wait for the timer. The same holds for the reset thread.
//    - Step 7 resets the device in a thread of its own, with no lock held and outside
//      every notification handler. IOUSBHostDevice::reset() may block, and must not be
//      called from the port's work loop. That thread also waits for the device to be
//      quiet, for a limited time. Nothing of this driver ever waits for that thread,
//      and the time limit of the wait runs in another one, so it also holds if reset()
//      should never return.
//
//  Boot-args:
//    -ibtwakeoff     do nothing at all (safety switch)
//    -ibtwakenokill  never restart bluetoothd (no steps 5 and 6)
//    -ibtreenum      detect the controller again after a fresh firmware load (step 7)
//
//  Results are published on this driver's own node in ioreg.
//
//  Copyright (c) 2026 brkbrlz16. MIT License, see LICENSE.
//

#include "IntelBTWakeFix.hpp"

#include <IOKit/IOLib.h>
#include <IOKit/IOMessage.h>
#include <IOKit/pwr_mgt/RootDomain.h>
#include <IOKit/usb/IOUSBHostDevice.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSOrderedSet.h>
#include <libkern/c++/OSString.h>
#include <libkern/libkern.h>
#include <kern/clock.h>
#include <pexpert/pexpert.h>
#include <sys/proc.h>
#include <sys/signal.h>

#define super IOService
OSDefineMetaClassAndStructors(IntelBTWakeFix, IOService)

static const char *const kVersion = "0.3.1";

static constexpr uint32_t kMaxWaitSeconds      = 5;
static constexpr uint32_t kVendorIntel         = 0x8087;
static constexpr uint32_t kClassWireless       = 0xE0;  // USB device class: wireless controller
static constexpr uint64_t kMinSleepNs          = 500000000ULL;  // a sleep, not clock jitter

// Measured with an AX210: 1247 ms with a firmware load, 12 to 56 ms without.
static constexpr uint32_t kFreshLoadMs         = 500;
// Together well below kMaxWaitSeconds, so that bluetoothd is held back all the time.
static constexpr uint64_t kQuietLimitNs        = 2000000000ULL;
static constexpr unsigned kSettleMs            = 250;
static constexpr unsigned kSecondTryMs         = 2000;
static constexpr uint8_t  kRemoteWakeBit       = 0x20;  // bmAttributes, USB 2.0 table 9-10

static const char *const kDaemon = "bluetoothd";

// ---------------------------------------------------------------------------
// Helpers
// ---------------------------------------------------------------------------

static bool numberIs(IOService *service, const char *key, uint32_t value)
{
    OSObject *object = service->copyProperty(key);
    OSNumber *number = OSDynamicCast(OSNumber, object);
    bool same = number && number->unsigned32BitValue() == value;
    OSSafeReleaseNULL(object);
    return same;
}

static bool isIntelBluetooth(IOService *service)
{
    return service && numberIs(service, "idVendor", kVendorIntel) &&
           numberIs(service, "bDeviceClass", kClassWireless);
}

static bool isTrue(IOService *service, const char *key)
{
    OSObject *object = service->copyProperty(key);
    OSBoolean *flag = OSDynamicCast(OSBoolean, object);
    bool yes = flag && flag->getValue();
    OSSafeReleaseNULL(object);
    return yes;
}

// Whether the device said, when it was detected, that it can wake the computer:
// 1 yes, 0 no, -1 unknown.
static int remoteWakeBit(IOService *service)
{
    IOUSBHostDevice *device = OSDynamicCast(IOUSBHostDevice, service);
    const StandardUSB::ConfigurationDescriptor *config = device ? device->getConfigurationDescriptor(0) : nullptr;
    if (!config)
        return -1;
    return (config->bmAttributes & kRemoteWakeBit) ? 1 : 0;
}

static uint32_t elapsedMs(uint64_t from, uint64_t to)
{
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(to - from, &ns);
    return static_cast<uint32_t>(ns / 1000000ULL);
}

// How long the machine has been asleep since boot. mach_absolute_time() stands still
// during sleep, mach_continuous_time() doesn't.
static uint64_t totalSleepNs()
{
    uint64_t awake = mach_absolute_time();
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(mach_continuous_time() - awake, &ns);
    return ns;
}

// IOKit labels every user client with the process that created it, for example
// "pid 166, bluetoothd". Returns that pid if the process is bluetoothd, else 0.
static int daemonPid(IOService *client)
{
    OSObject *object = client->copyProperty("IOUserClientCreator");
    OSString *creator = OSDynamicCast(OSString, object);
    const char *text = creator ? creator->getCStringNoCopy() : nullptr;
    int pid = 0;
    if (text && strncmp(text, "pid ", 4) == 0) {
        text += 4;
        for (int digits = 0; *text >= '0' && *text <= '9' && digits < 9; digits++)
            pid = pid * 10 + (*text++ - '0');
        if (strncmp(text, ", ", 2) != 0 || strcmp(text + 2, kDaemon) != 0)
            pid = 0;
    }
    OSSafeReleaseNULL(object);
    return pid;
}

// The pid of the bluetoothd that has an interface of this USB device open, or 0.
static int daemonUsing(IOService *device)
{
    IORegistryIterator *iterator =
        IORegistryIterator::iterateOver(device, gIOServicePlane, kIORegistryIterateRecursively);
    if (!iterator)
        return 0;
    // Everything below the device. The set retains its members.
    OSOrderedSet *entries = iterator->iterateAll();
    iterator->release();
    if (!entries)
        return 0;

    int found = 0;
    OSObject *object;
    for (unsigned int i = 0; !found && (object = entries->getObject(i)) != nullptr; i++) {
        IOService *client = OSDynamicCast(IOService, object);
        int pid = client ? daemonPid(client) : 0;
        if (!pid)
            continue;
        IOService *interface = client->getProvider();
        if (interface && entries->containsObject(interface) && interface->metaCast("IOUSBHostInterface") &&
            interface->isOpen(client))
            found = pid;
    }
    entries->release();
    return found;
}

// ---------------------------------------------------------------------------
// Setup and teardown
// ---------------------------------------------------------------------------

bool IntelBTWakeFix::start(IOService *provider)
{
    uint32_t value = 0;
    if (PE_parse_boot_argn("-ibtwakeoff", &value, sizeof(value))) {
        IOLog("IntelBTWakeFix: disabled by -ibtwakeoff\n");
        return false;
    }
    if (!super::start(provider))
        return false;

    // IOKit zeroes new objects, so everything not set here is 0, false or nullptr.
    stats.lastResult = "none yet";
    stats.lastRestart = "none yet";
    restartAllowed = !PE_parse_boot_argn("-ibtwakenokill", &value, sizeof(value));
    stats.reenum = "off (-ibtreenum is not set)";
    stats.wakeBefore = stats.wakeAfter = -1;
    if (PE_parse_boot_argn("-ibtreenum", &value, sizeof(value))) {
        resetCall = thread_call_allocate(resetFired, this);
        resetAllowed = resetCall != nullptr;
        stats.reenum = resetAllowed ? "waiting for a controller" : "off (out of memory)";
    }
    stateLock = IOLockAlloc();
    publishLock = IOLockAlloc();
    timer = thread_call_allocate(timerFired, this);
    bool ok = stateLock && publishLock && timer;

    if (ok) {
        accepting = true;
        // First the notifications that end a wait, then the one that begins it.
        powerNotifier = registerPrioritySleepWakeInterest(powerChange, this);
        OSDictionary *matching = serviceMatching("IOUSBHostDevice");
        if (matching) {
            // Only measures the load time, so the kext does without it if it has to.
            // It reports devices that already exist first. Those have been loading for
            // longer than what is measured from here on.
            seenNotifier = addMatchingNotification(gIOFirstPublishNotification, matching, deviceSeen, this);
            IOLockLock(stateLock);
            watching = true;
            IOLockUnlock(stateLock);
            backNotifier = addMatchingNotification(gIOMatchedNotification, matching, deviceBack, this);
            if (backNotifier)
                goneNotifier = addMatchingNotification(gIOTerminatedNotification, matching, deviceGone, this);
            matching->release();
        }
        ok = powerNotifier && backNotifier && goneNotifier;
    }

    if (!ok) {
        IOLog("IntelBTWakeFix: could not start, doing nothing\n");
        stop(provider);
        return false;
    }

    publish();
    IOLog("IntelBTWakeFix: %s ready\n", kVersion);
    return true;
}

// Also called by start() when it fails, so it copes with a partly set up object.
void IntelBTWakeFix::stop(IOService *provider)
{
    stopAccepting();
    // Waits for handlers that are still running. They need nothing this thread
    // holds, and a wait one of them tries to begin from now on is refused.
    removeNotifiers();
    endWait(kStopped);
    super::stop(provider);
}

// Only reached once no reference is left, so no timer or reset is pending or running
// (or this is its very last step) and no notification handler can run.
void IntelBTWakeFix::free()
{
    if (timer) {
        thread_call_free(timer);
        timer = nullptr;
    }
    if (resetCall) {
        thread_call_free(resetCall);
        resetCall = nullptr;
    }
    if (publishLock) {
        IOLockFree(publishLock);
        publishLock = nullptr;
    }
    if (stateLock) {
        IOLockFree(stateLock);
        stateLock = nullptr;
    }
    super::free();
}

void IntelBTWakeFix::stopAccepting()
{
    if (!stateLock)
        return;
    IOLockLock(stateLock);
    accepting = false;
    IOLockUnlock(stateLock);
}

void IntelBTWakeFix::removeNotifiers()
{
    if (seenNotifier) {
        seenNotifier->remove();
        seenNotifier = nullptr;
    }
    if (goneNotifier) {
        goneNotifier->remove();
        goneNotifier = nullptr;
    }
    if (backNotifier) {
        backNotifier->remove();
        backNotifier = nullptr;
    }
    if (powerNotifier) {
        powerNotifier->remove();
        powerNotifier = nullptr;
    }
}

// ---------------------------------------------------------------------------
// Events
// ---------------------------------------------------------------------------

// A USB device appeared. Its drivers haven't started yet.
bool IntelBTWakeFix::deviceSeen(void *target, void *, IOService *service, IONotifier *)
{
    if (isIntelBluetooth(service)) {
        IntelBTWakeFix *self = static_cast<IntelBTWakeFix *>(target);
        uint64_t id = service->getRegistryEntryID();
        IOLockLock(self->stateLock);
        self->seenId = id;
        self->seenAt = mach_absolute_time();
        self->seenNew = self->watching;
        IOLockUnlock(self->stateLock);
    }
    return true;
}

bool IntelBTWakeFix::deviceGone(void *target, void *, IOService *service, IONotifier *)
{
    if (isIntelBluetooth(service)) {
        IntelBTWakeFix *self = static_cast<IntelBTWakeFix *>(target);
        self->beginWait();          // first, because bluetoothd restarts quickly
        self->noteUser(service);    // its clients are still attached
    }
    return true;
}

// Also called once for every USB device that already exists when it is installed.
bool IntelBTWakeFix::deviceBack(void *target, void *, IOService *service, IONotifier *)
{
    if (isIntelBluetooth(service)) {
        IntelBTWakeFix *self = static_cast<IntelBTWakeFix *>(target);
        self->endWait(kDeviceBack);
        self->restartStuckUser();
        // May begin a new wait. IOKit still counts the device itself as busy here, so
        // there is no quiet moment in between.
        self->deviceReady(service);
    }
    return true;
}

IOReturn IntelBTWakeFix::powerChange(void *target, void *, UInt32 type, IOService *, void *, vm_size_t)
{
    if (type == kIOMessageSystemWillPowerOff || type == kIOMessageSystemWillRestart) {
        IntelBTWakeFix *self = static_cast<IntelBTWakeFix *>(target);
        self->stopAccepting();
        self->endWait(kShutdown);
    }
    // Not interested in sleep and wake messages: IOKit then expects no reply.
    return kIOReturnUnsupported;
}

void IntelBTWakeFix::timerFired(thread_call_param_t param, thread_call_param_t)
{
    IntelBTWakeFix *self = static_cast<IntelBTWakeFix *>(param);
    self->endWait(kTimeout);
    self->release();    // the timer's reference, possibly the last one
}

void IntelBTWakeFix::resetFired(thread_call_param_t param, thread_call_param_t)
{
    IntelBTWakeFix *self = static_cast<IntelBTWakeFix *>(param);
    self->resetDevice();
    self->release();    // the reset thread's reference, possibly the last one
}

// ---------------------------------------------------------------------------
// The wait
// ---------------------------------------------------------------------------

// stateLock held.
void IntelBTWakeFix::armTimerLocked()
{
    retain();
    if (thread_call_enter_delayed(timer, waitDeadline))
        release();      // it was armed already and has its reference
}

void IntelBTWakeFix::beginWait()
{
    // Busy first, bookkeeping second: see "Locking" at the top.
    adjustBusy(1);

    IOLockLock(stateLock);
    // A wait already running keeps its deadline, so a controller that keeps
    // dropping out can't stretch it.
    bool begin = accepting && !waiting;
    if (begin) {
        waiting = true;
        waitStart = mach_absolute_time();
        clock_interval_to_deadline(kMaxWaitSeconds, kSecondScale, &waitDeadline);
        stats.waits++;
        armTimerLocked();
    }
    IOLockUnlock(stateLock);

    if (!begin)
        adjustBusy(-1);
}

void IntelBTWakeFix::endWait(EndReason reason)
{
    if (!stateLock)
        return;

    IOLockLock(stateLock);
    uint64_t now = mach_absolute_time();
    if (waiting && reason == kTimeout && now < waitDeadline) {
        // A late timer of an earlier wait. The current wait goes on; make sure
        // that it has a timer.
        armTimerLocked();
        IOLockUnlock(stateLock);
        return;
    }
    if (!waiting) {
        IOLockUnlock(stateLock);
        return;
    }
    waiting = false;
    uint32_t ms = elapsedMs(waitStart, now);
    stats.lastMs = ms;
    if (ms > stats.longestMs)
        stats.longestMs = ms;
    stats.recent[stats.finished % kRecentWaits] = ms;
    stats.finished++;
    switch (reason) {
        case kDeviceBack:
            stats.deviceBack++;
            stats.lastResult = "controller back";
            break;
        case kTimeout:
            stats.timedOut++;
            stats.lastResult = "time limit reached";
            break;
        case kShutdown:
            stats.cancelled++;
            stats.lastResult = "ended by shutdown";
            break;
        case kStopped:
            stats.cancelled++;
            stats.lastResult = "ended by stop";
            break;
        case kNoReset:
            stats.noReset++;
            stats.lastResult = "ended, no reset";
            break;
    }
    bool timerCancelled = thread_call_cancel(timer);
    IOLockUnlock(stateLock);

    adjustBusy(-1);
    publish();
    // The cancelled timer's reference. The caller has one of its own.
    if (timerCancelled)
        release();
}

// ---------------------------------------------------------------------------
// A bluetoothd that got stuck
// ---------------------------------------------------------------------------

void IntelBTWakeFix::noteUser(IOService *device)
{
    int pid = restartAllowed ? daemonUsing(device) : 0;

    IOLockLock(stateLock);
    dropped = true;
    // A second drop with nobody using the controller doesn't make an earlier user less stuck.
    if (pid)
        userPid = pid;
    IOLockUnlock(stateLock);
}

void IntelBTWakeFix::restartStuckUser()
{
    IOLockLock(stateLock);
    bool check = dropped;
    int pid = userPid;
    bool ownReset = resetRunning;   // happens once per boot at most
    dropped = false;
    userPid = 0;                    // whatever is decided, it is decided once
    IOLockUnlock(stateLock);
    if (!check)
        return;

    const char *decision;
    if (!restartAllowed) {
        decision = "off (-ibtwakenokill)";
    } else if (!pid) {
        decision = "not needed: Bluetooth was off";
    } else {
        // The reference keeps the pid from being used again while it is checked and signalled.
        proc_t process = proc_find(pid);
        char name[32];
        name[0] = '\0';
        if (process)
            proc_name(pid, name, sizeof(name));

        if (!process || proc_exiting(process) || strcmp(name, kDaemon) != 0) {
            decision = "not needed: bluetoothd had quit";
        } else {
            uint64_t asleep = totalSleepNs();
            IOLockLock(stateLock);
            bool sleptSince = asleep >= restartSleepNs + kMinSleepNs;
            bool restart = accepting && (sleptSince || ownReset);
            if (restart) {
                restartSleepNs = asleep;
                stats.restarts++;
            }
            IOLockUnlock(stateLock);
            if (restart)
                proc_signal(pid, SIGKILL);
            decision = restart ? "restarted" : "skipped: no sleep since the last restart or boot";
        }
        if (process)
            proc_rele(process);
    }

    IOLockLock(stateLock);
    stats.lastRestart = decision;
    IOLockUnlock(stateLock);
    publish();
}

// ---------------------------------------------------------------------------
// A controller that was detected before its firmware was loaded
// ---------------------------------------------------------------------------

// The drivers of a controller have started, and its firmware is loaded.
void IntelBTWakeFix::deviceReady(IOService *device)
{
    uint64_t id = device->getRegistryEntryID();
    int wakeBit = resetAllowed ? remoteWakeBit(device) : -1;
    bool loaded = resetAllowed && isTrue(device, "FirmwareLoaded");

    IOLockLock(stateLock);
    // Used up, because IOKit can report the same device as matched again later.
    uint32_t ms = seenId == id ? elapsedMs(seenAt, mach_absolute_time()) : 0;
    // For a device older than this driver that is a lower limit: enough to call it a
    // fresh load, but not to call it anything else.
    bool known = seenId == id && (seenNew || ms >= kFreshLoadMs);
    stats.loadKnown = known;
    stats.loadMs = known ? ms : 0;
    seenId = 0;

    bool reset = false;
    if (resetRunning) {
        resetRunning = false;
        stats.backAfterReset = true;
        stats.loadAfterMs = stats.loadMs;
        stats.wakeAfter = wakeBit;
    } else if (resetAllowed && !resetUsed) {
        if (!known) {
            stats.reenum = "skipped: load time unknown";
        } else if (stats.loadMs < kFreshLoadMs) {
            stats.reenum = "not needed: firmware was already running";
        } else if (!loaded) {
            stats.reenum = "skipped: firmware did not load";
        } else if (!accepting) {
            stats.reenum = "skipped: shutting down";
        } else {
            reset = true;
            resetUsed = true;       // for good, whatever comes of it
            device->retain();
            resetTarget = device;
            stats.reenum = "started";
            stats.loadBeforeMs = stats.loadMs;
            stats.wakeBefore = wakeBit;
        }
    }
    IOLockUnlock(stateLock);

    if (reset) {
        beginWait();
        retain();
        if (thread_call_enter(resetCall))
            release();              // can't happen: it is entered once per boot
    }
    publish();
}

// Why the controller must not be reset right now, or nullptr.
const char *IntelBTWakeFix::resetObstacle(IOService *device)
{
    IOLockLock(stateLock);
    bool shuttingDown = !accepting;
    bool holding = waiting;
    IOLockUnlock(stateLock);

    if (shuttingDown)
        return "skipped: shutting down";
    if (device->isInactive())
        return "skipped: controller is gone";
    // bluetoothd isn't held back any more, and can open the controller at any time.
    if (!holding)
        return "skipped: took too long";
    if (daemonUsing(device))
        return "skipped: bluetoothd already uses the controller";
    return nullptr;
}

// Calls reset() once and notes the circumstances.
IOReturn IntelBTWakeFix::tryReset(IOUSBHostDevice *device, uint64_t since)
{
    Try t;
    t.ms = elapsedMs(since, mach_absolute_time());
    t.busy = device->getBusyState();
    t.power = device->getPowerState();
    t.open = device->isOpen();

    // Before the call, because the controller can be back before it returns.
    IOLockLock(stateLock);
    resetRunning = true;
    IOLockUnlock(stateLock);

    t.result = device->reset();

    IOLockLock(stateLock);
    if (t.result != kIOReturnSuccess)
        resetRunning = false;
    if (stats.tryCount < kMaxTries)
        stats.tries[stats.tryCount++] = t;
    IOLockUnlock(stateLock);
    return t.result;
}

// In a thread of its own.
void IntelBTWakeFix::resetDevice()
{
    uint64_t since = mach_absolute_time();
    IOLockLock(stateLock);
    IOService *device = resetTarget;
    resetTarget = nullptr;
    IOLockUnlock(stateLock);
    if (!device)
        return;

    // IOKit still counts the device as busy while it reports that the drivers have
    // started. Asked at that moment, the USB family answered kIOReturnNotReady. So let
    // IOKit finish: it wakes this thread, nothing is polled. The pause is for whatever
    // the USB port still does after that.
    device->waitQuiet(kQuietLimitNs);
    IOSleep(kSettleMs);

    IOReturn result = kIOReturnAborted;
    bool opened = false;
    IOUSBHostDevice *usb = OSDynamicCast(IOUSBHostDevice, device);
    const char *outcome = usb ? resetObstacle(device) : "skipped: not a USB device";
    if (!outcome) {
        result = tryReset(usb, since);
        outcome = result == kIOReturnSuccess ? "done" : "failed";

        // Refused, so nothing has been reset. One more try, with the device open.
        if (result == kIOReturnNotReady || result == kIOReturnNotOpen) {
            const char *obstacle = nullptr;
            if (result == kIOReturnNotReady) {
                IOSleep(kSecondTryMs);
                obstacle = resetObstacle(device);
            }
            if (obstacle) {
                outcome = obstacle;
            } else if (!usb->open(this)) {
                outcome = "failed: something else has the device open";
            } else {
                opened = true;
                result = tryReset(usb, since);
                outcome = result == kIOReturnSuccess ? "done" : "failed";
                // The old device can't go away while somebody has it open.
                if (usb->isOpen(this))
                    usb->close(this);
            }
        }
    }

    bool done = result == kIOReturnSuccess;
    IOLockLock(stateLock);
    if (done)
        stats.reenums++;
    stats.reenum = outcome;
    stats.resetOpened = opened;
    IOLockUnlock(stateLock);

    // Nothing is going to disappear: let bluetoothd go on. If the device went away all
    // the same, its return or the time limit ends the wait.
    if (!done && !device->isInactive())
        endWait(kNoReset);
    publish();
    device->release();
}

// ---------------------------------------------------------------------------
// Diagnostics
// ---------------------------------------------------------------------------

void IntelBTWakeFix::publish()
{
    // Held until everything is written, so older numbers never replace newer ones.
    IOLockLock(publishLock);

    IOLockLock(stateLock);
    Stats s = stats;
    IOLockUnlock(stateLock);

    // Newest first, for example "1240, 980, 1105"
    char recent[kRecentWaits * 12 + 1];
    recent[0] = '\0';
    size_t used = 0;
    uint32_t count = s.finished < kRecentWaits ? s.finished : kRecentWaits;
    for (uint32_t i = 0; i < count; i++) {
        uint32_t ms = s.recent[(s.finished - 1 - i) % kRecentWaits];
        int written = snprintf(recent + used, sizeof(recent) - used, i ? ", %u" : "%u", ms);
        if (written < 0 || static_cast<size_t>(written) >= sizeof(recent) - used)
            break;
        used += static_cast<size_t>(written);
    }

    setProperty("Version", kVersion);
    setProperty("Waits", s.waits, 32);
    setProperty("EndedControllerBack", s.deviceBack, 32);
    setProperty("EndedTimeLimit", s.timedOut, 32);
    setProperty("EndedShutdown", s.cancelled, 32);
    setProperty("EndedNoReset", s.noReset, 32);
    setProperty("LastWaitMs", s.lastMs, 32);
    setProperty("LongestWaitMs", s.longestMs, 32);
    setProperty("RecentWaitsMs", recent);
    setProperty("LastResult", s.lastResult);
    setProperty("Restarts", s.restarts, 32);
    setProperty("LastRestartCheck", s.lastRestart);

    static const char *const kBit[] = {"unknown", "no", "yes"};
    if (s.loadKnown)
        setProperty("LoadMs", s.loadMs, 32);
    else
        setProperty("LoadMs", "unknown");
    setProperty("Reenum", s.reenum);
    if (s.wakeBefore >= 0 || s.loadBeforeMs) {
        // For example "262 ms: 0xe00002d8, busy 0, open no, power 2"
        static const char *const kTry[kMaxTries] = {"ReenumTry1", "ReenumTry2"};
        for (uint32_t i = 0; i < kMaxTries; i++) {
            char text[80] = "none";
            const Try &t = s.tries[i];
            if (i < s.tryCount)
                snprintf(text, sizeof(text), "%u ms: 0x%08x, busy %u, open %s, power %u", t.ms,
                         static_cast<uint32_t>(t.result), t.busy, t.open ? "yes" : "no", t.power);
            setProperty(kTry[i], text);
        }
        setProperty("ReenumCount", s.reenums, 32);
        setProperty("ReenumOpenedDevice", s.resetOpened ? "yes" : "no");
        setProperty("ReenumControllerBack", s.backAfterReset ? "yes" : "no");
        setProperty("ReenumLoadMsBefore", s.loadBeforeMs, 32);
        setProperty("ReenumLoadMsAfter", s.loadAfterMs, 32);
        setProperty("ReenumRemoteWakeBefore", kBit[s.wakeBefore + 1]);
        setProperty("ReenumRemoteWakeAfter", kBit[s.wakeAfter + 1]);
    }

    IOLockUnlock(publishLock);
}
