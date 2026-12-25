# IntelBTWakeFix

A small kext for hackintoshes with **Intel USB Bluetooth** where Bluetooth takes **15 seconds or much longer to come back after sleep**. No Lilu needed.

> **0.2.0 is a test version.** It has been checked against Apple's kernel source and with automated tests. The restart of a stuck `bluetoothd` is new and not yet confirmed on real hardware.

## Do you have this problem?

After a wake that was slow to bring Bluetooth back, run:

```bash
log show --last 10m --style compact --predicate 'process == "bluetoothd" AND (eventMessage CONTAINS "FindTransportType" OR eventMessage CONTAINS "failed to appear" OR eventMessage CONTAINS "Transport layer initialization failed")'
```

If you see `FindTransportType -- UART Transport` and, about 15 seconds later, `port failed to appear after 15 seconds`, this is it. It happens when Bluetooth was left on during sleep.

There is a second form without those lines: Bluetooth shows as on after the wake, but no device works for half a minute or so.

## Cause

On some laptops the USB ports lose power during S3 sleep. On wake, the Bluetooth controller disappears and is back about 0.3 s later. What `bluetoothd` makes of that varies from wake to wake:

**It restarts too early**

1. `bluetoothd` notices the loss and restarts within about 0.05 s.
2. It looks for a USB controller, finds none yet, and assumes the built-in one of a real Mac. It waits 15 s for that before it gives up, restarts and finds the USB controller.

**It gets stuck**

1. `bluetoothd` keeps running and sees the controller come back.
2. It never opens it again, so every command fails. In our log it took 33 s until it was replaced.

BlueToolFixup's `-btlfxboardid` doesn't help here: `bluetoothd` then picks USB, but still expects Apple's own controller, and waited 17 s in our test.

## What it does

Before `bluetoothd` looks for a controller, it waits until nothing in IOKit's device tree is busy. IntelBTWakeFix uses exactly that:

- When an Intel USB Bluetooth controller disappears, it marks itself as busy, so `bluetoothd` waits.
- When the controller is back and its drivers have started (IntelBluetoothFirmware loads the firmware in that step), it clears the mark.
- If the controller isn't back within **5 seconds**, it clears the mark anyway.

For a `bluetoothd` that gets stuck:

- When the controller disappears, the kext notes which `bluetoothd` was using it. With Bluetooth off none is, and nothing more happens.
- If that same process still runs when the controller is back, the kext force-quits it (like `sudo pkill -9 bluetoothd`). macOS starts a new one at once, and that one finds the controller.
- It checks the process ID and name first, and does this **at most once between two sleeps**, so it can't become a loop.

It works with IOKit's own notifications. It polls nothing, patches nothing, never opens the USB device and doesn't touch other kexts.

**Side effect:** anything else that waits for the device tree to settle also waits, for 5 seconds at most. That includes the moment you unplug an Intel USB Bluetooth dongle.

## Install

Copy `IntelBTWakeFix.kext` to `EFI/OC/Kexts/` and add it to `Kernel → Add`:

| Key | Value |
|---|---|
| `BundlePath` | `IntelBTWakeFix.kext` |
| `ExecutablePath` | `Contents/MacOS/IntelBTWakeFix` |
| `PlistPath` | `Contents/Info.plist` |
| `MinKernel` | `21.0.0` |
| `Enabled` | `true` |

The position in the list doesn't matter. You still need IntelBluetoothFirmware.

**Boot-args** (none are needed):

| Boot-arg | Effect |
|---|---|
| `-ibtwakeoff` | turns the kext off completely |
| `-ibtwakenokill` | never restarts `bluetoothd`; the rest still works |

## Check it

```bash
ioreg -rc IntelBTWakeFix -d1 -w0 | grep -E '"(Version|Waits|Ended|LastWait|LongestWait|RecentWaits|LastResult|Restarts|LastRestartCheck)'
```

| Key | Meaning |
|---|---|
| `Waits` | how often the controller disappeared and a wait began |
| `EndedControllerBack` | waits that ended because the controller was back: the good case |
| `EndedTimeLimit` | waits that ran into the 5 s limit |
| `EndedShutdown` | waits cut short by a shutdown or restart |
| `LastWaitMs`, `LongestWaitMs` | length of the last and the longest wait, in milliseconds |
| `RecentWaitsMs` | the last eight, newest first |
| `LastResult` | how the last wait ended |
| `Restarts` | how often a stuck `bluetoothd` was restarted |
| `LastRestartCheck` | what was decided when the controller was last back: `restarted`, `not needed: …`, `skipped: …` or `off` |

The numbers start at 0 on every boot and are updated when a wait ends or the controller comes back.

## Building

GitHub Actions builds it on every push (`.github/workflows/build.yml`). On a Mac with the command line tools:

```bash
git clone --depth 1 https://github.com/acidanthera/MacKernelSDK.git
make
```

`Tests/` runs the real driver code against a small model of IOKit, to find deadlocks, races and waits that never end. The commands are at the top of `Tests/wakefix_test.cpp`.

## Credits and license

Written with Claude (Anthropic). Built with [MacKernelSDK](https://github.com/acidanthera/MacKernelSDK). MIT License, see [LICENSE](LICENSE).
