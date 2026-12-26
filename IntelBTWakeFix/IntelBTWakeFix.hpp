//
//  IntelBTWakeFix.hpp
//  IntelBTWakeFix
//
//  Makes bluetoothd wait for an Intel USB Bluetooth controller that is
//  re-enumerating after a wake, and restarts a bluetoothd that got stuck because
//  of it. See IntelBTWakeFix.cpp for how and why.
//
//  Copyright (c) 2026 brkbrlz16. MIT License, see LICENSE.
//

#ifndef IntelBTWakeFix_hpp
#define IntelBTWakeFix_hpp

#include <IOKit/IOService.h>
#include <IOKit/IOLocks.h>
#include <kern/thread_call.h>

class IOUSBHostDevice;

class IntelBTWakeFix : public IOService {
    OSDeclareDefaultStructors(IntelBTWakeFix)

public:
    bool start(IOService *provider) override;
    void stop(IOService *provider) override;
    void free() override;

private:
    enum EndReason { kDeviceBack, kTimeout, kShutdown, kStopped, kNoReset };

    static constexpr unsigned kRecentWaits = 8;
    static constexpr unsigned kMaxTries    = 2;

    // One call of reset(), and what the device looked like right before it
    struct Try {
        uint32_t ms;                // since the drivers had started
        uint32_t busy;              // IOKit's busy count of the device
        uint32_t power;             // 0 off, 1 suspended, 2 on
        bool open;                  // by somebody else
        IOReturn result;            // of reset(), or kIOReturnExclusiveAccess
    };

    struct Stats {
        uint32_t waits;             // waits started
        uint32_t deviceBack;        // ended because the controller was back
        uint32_t timedOut;          // ended by the time limit
        uint32_t cancelled;         // ended by shutdown or by stop()
        uint32_t noReset;           // ended because the controller was not reset after all
        uint32_t lastMs;
        uint32_t longestMs;
        uint32_t recent[kRecentWaits];  // ring buffer, entry n at n % kRecentWaits
        uint32_t finished;              // waits written to recent
        const char *lastResult;
        uint32_t restarts;              // bluetoothd processes restarted
        const char *lastRestart;        // what was decided when the controller was last back

        bool loadKnown;                 // loadMs was measured
        uint32_t loadMs;                // how long the drivers took to start, last time
        uint32_t reenums;               // successful resets, 0 or 1
        const char *reenum;             // what was decided about the reset
        uint32_t tryCount;
        Try tries[kMaxTries];
        bool resetOpened;               // the device could be opened for it
        bool backAfterReset;
        uint32_t loadBeforeMs;
        uint32_t loadAfterMs;
        int wakeBefore;                 // Remote Wakeup bit: 1, 0, or -1 if unknown
        int wakeAfter;
    };

    // Both serialise short, non-blocking sections. Order: publishLock, then
    // stateLock. No IOKit call that can wait is made while stateLock is held.
    IOLock *stateLock;
    IOLock *publishLock;

    thread_call_t timer;
    thread_call_t resetCall;        // nullptr if the re-enumeration is switched off
    IONotifier *seenNotifier;
    IONotifier *goneNotifier;
    IONotifier *backNotifier;
    IONotifier *powerNotifier;

    // Protected by stateLock
    bool accepting;                 // new waits are allowed
    bool waiting;                   // this object holds one busy count
    uint64_t waitStart;
    uint64_t waitDeadline;
    bool dropped;                   // a controller disappeared and none has been back since
    int userPid;                    // the bluetoothd that was using it then, 0 if none
    uint64_t restartSleepNs;        // total time asleep at the last restart
    bool watching;                  // devices reported from now on are new ones
    uint64_t seenId;                // registry ID of the last new controller, 0 if none
    uint64_t seenAt;                // when it appeared, or when this driver started if later
    bool seenNew;                   // it appeared after this driver started
    bool resetUsed;                 // the one reset of this boot has been decided on
    bool resetRunning;              // the controller is dropping out because of it
    IOService *resetTarget;         // retained, handed over to the reset thread
    Stats stats;

    // Set once in start()
    bool restartAllowed;
    bool resetAllowed;

    static bool deviceSeen(void *target, void *ref, IOService *service, IONotifier *notifier);
    static bool deviceGone(void *target, void *ref, IOService *service, IONotifier *notifier);
    static bool deviceBack(void *target, void *ref, IOService *service, IONotifier *notifier);
    static IOReturn powerChange(void *target, void *ref, UInt32 type, IOService *provider,
                                void *argument, vm_size_t argSize);
    static void timerFired(thread_call_param_t self, thread_call_param_t unused);
    static void resetFired(thread_call_param_t self, thread_call_param_t unused);

    void beginWait();
    void endWait(EndReason reason);
    void armTimerLocked();
    void noteUser(IOService *device);
    void restartStuckUser();
    void deviceReady(IOService *device);
    void resetDevice();
    const char *resetObstacle(IOService *device);
    IOReturn tryReset(IOUSBHostDevice *device, uint64_t since);
    void stopAccepting();
    void removeNotifiers();
    void publish();
};

#endif /* IntelBTWakeFix_hpp */
