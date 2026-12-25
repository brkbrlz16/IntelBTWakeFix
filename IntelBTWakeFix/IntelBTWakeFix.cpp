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
//  Nothing is polled or patched, no other driver is touched, and the USB device
//  is never opened: only two of its registry properties are read.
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
//    - An armed or running timer owns a reference to this object, so nothing ever
//      has to wait for the timer.
//
//  Boot-arg:
//    -ibtwakeoff     do nothing at all (safety switch)
//
//  Results are published on this driver's own node in ioreg.
//
//  Copyright (c) 2026 brkbrlz16. MIT License, see LICENSE.
//

#include "IntelBTWakeFix.hpp"

#include <IOKit/IOLib.h>
#include <IOKit/IOMessage.h>
#include <IOKit/pwr_mgt/RootDomain.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/libkern.h>
#include <kern/clock.h>
#include <pexpert/pexpert.h>

#define super IOService
OSDefineMetaClassAndStructors(IntelBTWakeFix, IOService)

static const char *const kVersion = "0.1.0";

static constexpr uint32_t kMaxWaitSeconds      = 5;
static constexpr uint32_t kVendorIntel         = 0x8087;
static constexpr uint32_t kClassWireless       = 0xE0;  // USB device class: wireless controller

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

static uint32_t elapsedMs(uint64_t from, uint64_t to)
{
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(to - from, &ns);
    return static_cast<uint32_t>(ns / 1000000ULL);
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

// Only reached once no reference is left, so no timer is armed or running (or this
// is its very last step) and no notification handler can run.
void IntelBTWakeFix::free()
{
    if (timer) {
        thread_call_free(timer);
        timer = nullptr;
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

bool IntelBTWakeFix::deviceGone(void *target, void *, IOService *service, IONotifier *)
{
    if (isIntelBluetooth(service))
        static_cast<IntelBTWakeFix *>(target)->beginWait();
    return true;
}

// Also called once for every USB device that already exists when it is installed.
bool IntelBTWakeFix::deviceBack(void *target, void *, IOService *service, IONotifier *)
{
    if (isIntelBluetooth(service))
        static_cast<IntelBTWakeFix *>(target)->endWait(kDeviceBack);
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
    setProperty("LastWaitMs", s.lastMs, 32);
    setProperty("LongestWaitMs", s.longestMs, 32);
    setProperty("RecentWaitsMs", recent);
    setProperty("LastResult", s.lastResult);

    IOLockUnlock(publishLock);
}
