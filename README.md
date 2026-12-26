# IntelBTWakeFix

A small kext for hackintoshes with **Intel USB Bluetooth** where Bluetooth takes **15 seconds or much longer to come back after sleep**. No Lilu needed.

> **Tested on one laptop so far:** Huawei MateBook 16 (Ryzen 7 5800H) with an Intel AX210, macOS Tahoe 26.7.1, S3 sleep. Bluetooth came back in 0.7 to 1.3 seconds on 25 of 25 wakes, see [Tested](#tested). Reports from other machines are welcome.

## Do you have this problem?

After a wake that was slow to bring Bluetooth back, run:

```bash
log show --last 10m --style compact --predicate 'process == "bluetoothd" AND (eventMessage CONTAINS "FindTransportType" OR eventMessage CONTAINS "failed to appear" OR eventMessage CONTAINS "Transport layer initialization failed")'
```

If you see `FindTransportType -- UART Transport` and, about 15 seconds later, `port failed to appear after 15 seconds`, this is it. It happens when Bluetooth was left on during sleep.

There is a second form without those lines, and it was the more common one in our test: Bluetooth shows as on after the wake, but no device works for half a minute or so.

## Cause

On some laptops the USB ports lose power during S3 sleep. On wake, the Bluetooth controller disappears and is back about 0.3 s later. What `bluetoothd` makes of that varies from wake to wake:

**It restarts too early**

1. `bluetoothd` notices the loss and restarts within about 0.05 s.
2. It looks for a USB controller, finds none yet, and assumes the built-in one of a real Mac. It waits 15 s for that before it gives up, restarts and finds the USB controller.

**It gets stuck** (the more common case: 17 of 25 wakes in our test)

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

It works with IOKit's own notifications. It polls nothing, patches nothing and doesn't touch other kexts. Unless you add `-ibtreenum`, it only looks at the USB device and never opens or resets it.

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
| `-ibtreenum` | **experimental:** makes macOS detect the controller again after a fresh firmware load, see below |

### `-ibtreenum`: the first sleep after a boot

On the test laptop, a Bluetooth mouse can't end the first sleep after a boot, but it can end every later one. On a normal boot, macOS detects the controller before its firmware is loaded. Every wake detects it again, with the firmware already running, and from then on the mouse works.

With `-ibtreenum` the kext does that second detection shortly after the firmware load:

- **When:** the firmware loaded, and the controller's drivers took 500 ms or longer to start. On the test laptop that is about 1250 ms with a firmware load and 12 to 56 ms without.
- **What:** one USB reset of the controller, as soon as macOS is done setting it up and before `bluetoothd` uses it. `bluetoothd` waits in the meantime, for 5 seconds at most.
- **If macOS refuses the reset as "not ready":** one second try, 2 seconds later, with the USB device opened for a moment.
- **Limits:** at most one reset per boot, and never more than two tries. It is skipped if `bluetoothd` already uses the controller, or during a shutdown.

**Not proven yet:** whether this is enough to make the mouse work. In the first test, with version 0.3.0, macOS refused the reset, probably because it came too early. If the controller doesn't come back after the reset, Bluetooth is gone until you restart without the boot-arg.

## Check it

```bash
ioreg -rc IntelBTWakeFix -d1 -w0 | grep -E '"(Version|Waits|Ended|LastWait|LongestWait|RecentWaits|LastResult|Restarts|LastRestartCheck|LoadMs|Reenum)'
```

| Key | Meaning |
|---|---|
| `Waits` | how often the controller disappeared and a wait began |
| `EndedControllerBack` | waits that ended because the controller was back: the good case |
| `EndedTimeLimit` | waits that ran into the 5 s limit |
| `EndedShutdown` | waits cut short by a shutdown or restart |
| `EndedNoReset` | waits that ended because the reset of `-ibtreenum` failed or was skipped |
| `LastWaitMs`, `LongestWaitMs` | length of the last and the longest wait, in milliseconds |
| `RecentWaitsMs` | the last eight, newest first |
| `LastResult` | how the last wait ended |
| `Restarts` | how often a stuck `bluetoothd` was restarted |
| `LastRestartCheck` | what was decided when the controller was last back: `restarted`, `not needed: …`, `skipped: …` or `off` |
| `LoadMs` | how long the controller's drivers took to start, last time; `unknown` if the controller was there before the kext |
| `Reenum` | what was decided for `-ibtreenum`: `done`, `failed`, `not needed: …`, `skipped: …` or `off`; `started` while it is under way |

Once a reset was planned, these are there too:

| Key | Meaning |
|---|---|
| `ReenumCount` | `1` if the reset worked |
| `ReenumTry1`, `ReenumTry2` | for each try: the time since the drivers had started, macOS's answer (`0x00000000` is success, `0xe00002d8` is "not ready"), and the state of the USB device right before it: IOKit's busy count, whether it was open, and its power state (0 off, 1 asleep, 2 on) |
| `ReenumOpenedDevice` | whether the kext had to open the USB device for it |
| `ReenumControllerBack` | whether the controller came back |
| `ReenumLoadMsBefore`, `ReenumLoadMsAfter` | `LoadMs` of both detections; a high second value means that the firmware was lost and loaded again |
| `ReenumRemoteWakeBefore`, `ReenumRemoteWakeAfter` | whether the controller said that it can wake the computer |

The numbers start at 0 on every boot and are updated when a wait ends or the controller comes back.

## Tested

Huawei MateBook 16 (Ryzen 7 5800H, SMBIOS MacBookPro16,2), Intel AX210 (`8087:0032`), macOS Tahoe 26.7.1, S3 sleep, with IntelBluetoothFirmware, BlueToolFixup and BTLEAdvFixup. Bluetooth was left on, and the numbers are from one boot with version 0.2.0: 25 wakes, 20 of them scheduled background wakes during one night.

| | Before | With IntelBTWakeFix |
|---|---|---|
| `bluetoothd` restarts too early | 16 s | 0.7 to 1.1 s (8 of 25 wakes) |
| `bluetoothd` gets stuck | 34 s | 0.7 to 1.3 s (17 of 25 wakes) |

The times are from the moment the controller disappears until Bluetooth is on. A mouse needs another second or two to reconnect. The longest wait was 0.39 s, so the 5 s limit was never reached.

## Known issues

- **A Bluetooth mouse can't end the first sleep after a boot** on the test laptop. Every later sleep can be ended with the mouse. It also happened before this kext was installed, and restarting `bluetoothd` before that first sleep doesn't help. `-ibtreenum` is an attempt to fix it, see [above](#-ibtreenum-the-first-sleep-after-a-boot).

## Building

GitHub Actions builds it on every push (`.github/workflows/build.yml`). On a Mac with the command line tools:

```bash
git clone --depth 1 https://github.com/acidanthera/MacKernelSDK.git
make
```

`Tests/` runs the real driver code against a small model of IOKit, to find deadlocks, races and waits that never end. The commands are at the top of `Tests/wakefix_test.cpp`.

## Credits and license

Written with Claude (Anthropic). Built with [MacKernelSDK](https://github.com/acidanthera/MacKernelSDK). MIT License, see [LICENSE](LICENSE).
