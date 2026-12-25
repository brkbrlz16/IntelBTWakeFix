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

class IntelBTWakeFix : public IOService {
    OSDeclareDefaultStructors(IntelBTWakeFix)

public:
    bool start(IOService *provider) override;
    void stop(IOService *provider) override;
    void free() override;

private:
    enum EndReason { kDeviceBack, kTimeout, kShutdown, kStopped };

    static constexpr unsigned kRecentWaits = 8;

    struct Stats {
        uint32_t waits;             // waits started
        uint32_t deviceBack;        // ended because the controller was back
        uint32_t timedOut;          // ended by the time limit
        uint32_t cancelled;         // ended by shutdown or by stop()
        uint32_t lastMs;
        uint32_t longestMs;
        uint32_t recent[kRecentWaits];  // ring buffer, entry n at n % kRecentWaits
        uint32_t finished;              // waits written to recent
        const char *lastResult;
        uint32_t restarts;              // bluetoothd processes restarted
        const char *lastRestart;        // what was decided when the controller was last back
    };

    // Both serialise short, non-blocking sections. Order: publishLock, then
    // stateLock. No IOKit call that can wait is made while stateLock is held.
    IOLock *stateLock;
    IOLock *publishLock;

    thread_call_t timer;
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
    Stats stats;

    bool restartAllowed;            // set once in start()

    static bool deviceGone(void *target, void *ref, IOService *service, IONotifier *notifier);
    static bool deviceBack(void *target, void *ref, IOService *service, IONotifier *notifier);
    static IOReturn powerChange(void *target, void *ref, UInt32 type, IOService *provider,
                                void *argument, vm_size_t argSize);
    static void timerFired(thread_call_param_t self, thread_call_param_t unused);

    void beginWait();
    void endWait(EndReason reason);
    void armTimerLocked();
    void noteUser(IOService *device);
    void restartStuckUser();
    void stopAccepting();
    void removeNotifiers();
    void publish();
};

#endif /* IntelBTWakeFix_hpp */
