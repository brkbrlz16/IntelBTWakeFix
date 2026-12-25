# IntelBTWakeFix

A small kext for hackintoshes with **Intel USB Bluetooth** where Bluetooth takes **15 to 18 seconds to come back after sleep**. No Lilu needed.

> **0.1.0 is a first test version.** It has been checked against Apple's kernel source and with automated tests, but not yet on real hardware.

## Do you have this problem?

After a wake that was slow to bring Bluetooth back, run:

```bash
log show --last 10m --style compact --predicate 'process == "bluetoothd" AND (eventMessage CONTAINS "FindTransportType" OR eventMessage CONTAINS "failed to appear" OR eventMessage CONTAINS "Transport layer initialization failed")'
```

If you see `FindTransportType -- UART Transport` and, about 15 seconds later, `port failed to appear after 15 seconds`, this is it. It happens when Bluetooth was left on during sleep.

## Cause

On some laptops the USB ports lose power during S3 sleep. On wake:

1. The Bluetooth controller disappears, and is back about 0.3 s later.
2. `bluetoothd` notices the loss and restarts within about 0.05 s.
3. It looks for a USB controller, finds none yet, and assumes the built-in one of a real Mac. It waits 15 s for that before it gives up, restarts and finds the USB controller.

BlueToolFixup's `-btlfxboardid` doesn't help here: `bluetoothd` then picks USB, but still expects Apple's own controller, and waited 17 s in our test.

## What it does

Before `bluetoothd` looks for a controller, it waits until nothing in IOKit's device tree is busy. IntelBTWakeFix uses exactly that:

- When an Intel USB Bluetooth controller disappears, it marks itself as busy, so `bluetoothd` waits.
- When the controller is back and its drivers have started (IntelBluetoothFirmware loads the firmware in that step), it clears the mark.
- If the controller isn't back within **5 seconds**, it clears the mark anyway.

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

**Boot-arg:** `-ibtwakeoff` turns the kext off completely.

## Check it

```bash
ioreg -rc IntelBTWakeFix -d1 -w0 | grep -E '"(Version|Waits|Ended|LastWait|LongestWait|RecentWaits|LastResult)'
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

The numbers start at 0 on every boot and are updated when a wait ends.

## Building

GitHub Actions builds it on every push (`.github/workflows/build.yml`). On a Mac with the command line tools:

```bash
git clone --depth 1 https://github.com/acidanthera/MacKernelSDK.git
make
```

`Tests/` runs the real driver code against a small model of IOKit, to find deadlocks, races and waits that never end. The commands are at the top of `Tests/wakefix_test.cpp`.

## Credits and license

Written with Claude (Anthropic). Built with [MacKernelSDK](https://github.com/acidanthera/MacKernelSDK). MIT License, see [LICENSE](LICENSE).
