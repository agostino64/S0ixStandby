# DeepIdleInputWake

Optional companion kext (a Lilu plugin) that lets the internal **PS/2 keyboard**
(VoodooPS2) and an **I2C-HID trackpad** (VoodooI2C) wake macOS from Deep Idle.
Trackpad wake requires a working GPIO or APIC interrupt. A trackpad running in
[polling mode](#trackpads-in-polling-mode) cannot wake the system from Deep Idle.
S0ixStandby.kext itself stays plain IOKit; this kext is only needed for
keyboard/trackpad wake.

## Why it is needed

The power button and the lid can be made to wake Deep Idle from ACPI alone
(a `PRW0` on the EC's GPE). The keyboard and the trackpad cannot: they signal
through IOAPIC interrupts (IRQ 1 for the 8042, the GPIO controller's line for a
trackpad in GPIO mode), not through GPEs.

- `AppleACPIPlatformExpert::sleepPlatform` → `picSleepWake(1)` masks every
  IOAPIC line, and in Deep Idle only the SCI is reopened.
- VoodooPS2 turns the keyboard off in the 8042, and VoodooI2CHID masks the
  trackpad's GPIO pin, before the platform sleeps.

## What it does

Two Lilu routes in AppleACPIPlatform:

- `sleepPlatform` (all drivers already asleep): re-enable the keyboard in the
  8042 (keyboard IRQ and clock on in the command byte, `0xF4`) and unmask the
  trackpad's pin through VoodooGPIO's `enableInterrupt`.
- `picSleepWake(1)`: after the lines are masked, reopen the keyboard and
  trackpad lines with `AppleAPICInterruptController::callPlatformFunction("HandleSleepWake", 2, line)`.
- `picSleepWake(0)`: before AppleAPIC restores the lines, mask the pin again
  (`disableInterrupt`): the trackpad driver is still asleep and its level
  interrupt would keep firing. Also done when `sleepPlatform` returns (aborted sleep).

Nothing machine-specific is hard-coded. The trackpad is the VoodooI2C device
named `TPD0`/`TPAD`/`TPL0`… (or the only one with an interrupt), its pin is
VoodooI2C's `gpioPin`, and its line is the GPIO controller's
`IOInterruptSpecifiers` (or the device's own line in APIC mode). VoodooGPIO
knows each platform's registers and only enables pins that a driver
registered. If anything does not match, that part stays off.

Based on `kern_g15_kbdwake.cpp` by rodgod-rr
([WhateverXe #80](https://github.com/b00t0x/WhateverXe/issues/80)), written for a
Dell G15 5530 with its trackpad pad hard-coded.

## Trackpads in polling mode

VoodooI2CHID uses a software timer to read I2C input reports in polling mode.
It disables that timer when the device enters its sleep state and re-enables
it after the system resumes. Touches can be read while the system is awake.
During Deep Idle, a touch cannot run the polling timer or deliver an interrupt
through the driver's polling path. [VoodooI2CHID driver source](https://github.com/VoodooI2C/VoodooI2CHID/blob/master/VoodooI2CHID/VoodooI2CHIDDevice.cpp)

DeepIdleInputWake arms an existing hardware interrupt. In GPIO mode it unmasks
the registered VoodooGPIO pin and reopens the GPIO controller's IOAPIC line.
In APIC mode it reopens the trackpad's IOAPIC line directly. Either path lets an
interrupt reach the processor while it is idle. Boot arguments such as
`diwtppin` and `diwtpirq` only select an existing pin or line and cannot
turn a polling device into an interrupt-driven device.

Automatic detection looks for `GPIO` or `APIC` in the device's
`Interrupt Mode` property. If your device supports interrupts, check whether
`-vi2c-force-polling` or a `force-polling` property forces polling.
Keyboard wake is configured separately.
[VoodooI2C polling mode documentation](https://github.com/VoodooI2C/VoodooI2C/blob/master/Documentation/Polling%20Mode.md)

## Build and install

GitHub Actions builds separate Release and Debug artifacts. To build locally
from the repository root on macOS, run:

```
git clone --depth 1 https://github.com/acidanthera/MacKernelSDK
git clone --depth 1 https://github.com/acidanthera/Lilu
make -C DeepIdleInputWake             # Release
make -C DeepIdleInputWake DEBUG=1     # Debug
```

`DeepIdleInputWake/build/Release/DeepIdleInputWake.kext` → `EFI/OC/Kexts/` and
`Kernel > Add` after Lilu, VoodooPS2Controller and VoodooI2C. No boot-args are
needed when detection works.

## Boot-args (all optional)

| Boot-arg | Effect |
|---|---|
| `-diwoff` | don't load |
| `-diwnokbd` | no keyboard wake |
| `-diwnotp` | no trackpad wake |
| `diwkbdirq=N` | keyboard IOAPIC line (default: the PS/2 ACPI device, else ISA IRQ 1) |
| `diwtpdev=NAME` | VoodooI2C device of the trackpad (e.g. `TPD0`) |
| `diwtppin=N` | pin override for a trackpad already in GPIO mode, using VoodooGPIO numbering (`gpioPin` in IORegistry) |
| `diwtpirq=N` | trackpad line: the GPIO controller's (or the device's in APIC mode) |
| `-diwdbg` | debug log |
| `-diwbeta` | allow macOS newer than Tahoe |

Manual values take precedence over detection. Lilu does not load the kext in
safe mode.

## Check

```
ioreg -l -w0 -d1 | grep -E '"DeepIdleInputWake[A-Za-z]*" = '
```

- `DeepIdleInputWakeKeyboard`, `DeepIdleInputWakeTrackpad`: what was found
  (published at the first sleep), e.g. `TPD0, GPIO pin 3 (VoodooI2C) on GPI0, IRQ 14 (ACPI)`.
- `DeepIdleInputWake`: `Routed = 1` once both routes are in place; `KbdState` /
  `TpState` 1 = ready (TpState 2 off, 3 no device, 4 several candidates → `diwtpdev`,
  5 polling mode, 6 no VoodooGPIO, 7 line not found → `diwtpirq`; KbdState 2 off,
  3 no VoodooPS2, 4 bad line); `*Reopen`, `TpEnableRet`, `TpDisableRet` 0 = success.

A polling trackpad may report `TpState = 3` because automatic detection only
considers GPIO and APIC devices. If `diwtpdev=NAME` explicitly selects a device
in polling mode, it can report `TpState = 5` instead. Check the device's
`Interrupt Mode` in IORegistry to confirm its mode.

A keyboard wake shows in `pmset -g log` as `DarkWake to FullWake from Deep Idle
… due to UserActivity Assertion`. When testing, make sure nothing denies system
sleep (`pmset -g assertions | grep -i deny`): with such an assertion (Internet
Sharing, or a virtual machine using shared networking) macOS only enters
DarkWake and any key "wakes" a machine that never slept.

## Tested

Dell Latitude 3420 (Core i5, Tiger Lake-U), macOS Tahoe 26.7.3 (25G342),
VoodooPS2Controller 2.3.7, VoodooI2C 2.9.1 (ELAN I2C-HID trackpad on `TPD0`,
GPIO pin 3 = GPP_B3, IRQ 14), S0ixStandby 0.5.19, WhateverXe 0.8.6 with #203:
keyboard, trackpad, lid and power-button wakes from Deep Idle on battery.

HP EliteBook 840 G8 (Core i7, Tiger Lake-LP), macOS Tahoe 26.7.3 (25G342),
VoodooPS2Controller, VoodooI2C (Synaptics `TPD0` in polling mode, no
VoodooGPIO), S0ixStandby 0.6.6, WhateverXe 0.8.6 with #203: keyboard wake
works (`KbdState 1`, IRQ 1); no stray wakes and no effect on sleep depth
(S0i3.0 97 % of SLP_S0 with keyboard wake armed). The trackpad can't wake
in polling mode (`TpState 3`): it has no interrupt; use `-diwnotp`.
