# DeepIdleInputWake

Optional companion kext (a Lilu plugin) that lets the internal **PS/2 keyboard**
(VoodooPS2) and an **I2C-HID trackpad** (VoodooI2C) wake macOS from Deep Idle.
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

### One keystroke or click = full wake

On Intel, XNU decides between DarkWake and FullWake right after the platform
returns from sleep (`IOPMrootDomain::powerChangeDone`), from the root domain's
`Wake Type`: `User` → full wake, nothing → dark wake. An IRQ 1 or GPIO wake
leaves it empty, so macOS wakes dark, and the keystroke that would promote it is
usually lost: VoodooPS2 resets the 8042 at wake (`resetController` →
`flushDataPort`, `initKeyboard` resets its ring buffer), and a key event that
gets through before XNU's wake evaluation is dropped after a lid-close sleep.
The second key then promotes the dark wake. A trackpad click behaves the same
way: it wakes dark and does not come out of VoodooI2CHID's resume as user
activity, so a second click was needed.

The kext reports the keystroke or the click the way a Mac's platform driver
does:

- `picSleepWake(0)` (interrupts still off, IRQ 1 not serviced yet): if the
  8042 holds a keyboard byte, it is read; only a make code or an `E0`/`E1`
  prefix counts. ACK, BAT, resend, error, break codes and aux data don't, so
  RTC, maintenance, network, lid and power-button wakes are not affected. The
  byte is not typed (VoodooPS2 would discard it anyway).
- Same place, for the trackpad: VoodooGPIO has no way to tell whether its pin
  fired (`disableInterrupt` clears the status), so the redirection entry of
  the trackpad's IOAPIC line is read (IOAPIC located through the ACPI MADT;
  the other CPUs are halted and interrupts are off, so nothing else uses the
  IOAPIC's index register then, and it is put back). A level-triggered entry
  with Remote IRR set was delivered during the halt and not serviced yet: the
  trackpad pin, the only one armed on that line, raised it.
- `IOPlatformWakeAction` (XNU's wake queue, after `sleepPlatform` returned and
  before the root domain reads `Wake Type`; received by a second IOService,
  personality `DeepIdleInputWakeAction` on IOResources): after a keystroke
  or trackpad wake from Deep Idle, `_LID` of the ACPI lid (`PNP0C0D`) is evaluated; with
  the lid open and no wake type already published, `Wake Type = User`. macOS
  then goes straight to FullWake: no dark wake, no promotion.

No synthetic HID event, no polling, nothing changes before or during the halt.
With the lid closed (or `_LID` failing) the wake stays a dark wake as before.

Only a click wakes, not a light touch: VoodooI2CHID puts the touchpad in the
I2C-HID SLEEP power state at sleep, where many touchpads stop scanning for
touches and only raise their interrupt for a button press. Waking on touch would need
the touchpad kept scanning through Deep Idle (more power, and wakes from
anything brushing it).

Nothing machine-specific is hard-coded. The trackpad is the VoodooI2C device
named `TPD0`/`TPAD`/`TPL0`… (or the only one with an interrupt), its pin is
VoodooI2C's `gpioPin`, and its line is the GPIO controller's
`IOInterruptSpecifiers` (or the device's own line in APIC mode). VoodooGPIO
knows each platform's registers and only enables pins that a driver
registered. If anything does not match, that part stays off.

Based on `kern_g15_kbdwake.cpp` by rodgod-rr
([WhateverXe #80](https://github.com/b00t0x/WhateverXe/issues/80)), written for a
Dell G15 5530 with its trackpad pad hard-coded.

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
| `-diwnofullwake` | keyboard and trackpad wakes stay dark wakes (previous behavior; the 8042 byte is left alone) |
| `-diwnotpfullwake` | trackpad wakes stay dark wakes (its IOAPIC line is not read) |
| `-diwnolid` | report a keyboard or trackpad wake as a user wake without checking `_LID` |
| `diwkbdirq=N` | keyboard IOAPIC line (default: the PS/2 ACPI device, else ISA IRQ 1) |
| `diwtpdev=NAME` | VoodooI2C device of the trackpad (e.g. `TPD0`) |
| `diwtppin=N` | trackpad GPIO pin in VoodooGPIO numbering (= `gpioPin` in ioreg; GPP_B3 on Tiger Lake-LP is 3) |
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
- Keystroke wakes (same dictionary): `WakeAction = 1` when the wake action was
  requested; `WakeActions` counts its calls (one per wake);
  `WakeActionEarly` must stay 0. `KbdWakeByte` is what the 8042 held at wake
  (0 nothing, 1 make code, 2 `E0`/`E1` prefix, 3 break, 4 ACK/BAT/resend/echo,
  5 error, 6 aux data, 7 not read: `-diwnofullwake` or no wake action; the
  scancode itself is not kept). `KbdUserWakes` counts keystroke wakes,
  `UserWakePublished` those reported as `Wake Type = User`. `UserWakeResult`
  for the last one: 1 published, 2 already `User`, 3 the platform set another type (kept), 4 lid closed,
  5 `_LID` failed, 6 not a Deep Idle sleep. `LidAtWake`: 1 open, 2 closed,
  3 no lid device, 4 `_LID` failed, 5 check off.
- Trackpad wakes (same dictionary): `TpLineMap` 1 = its IOAPIC was found and
  mapped (2 no MADT, 3 no IOAPIC for the line, 4 map failed); `TpLineAtWake`
  for the last wake: 1 pending (trackpad wake), 2 idle, 3 edge-triggered line
  (not usable), 4 line past the IOAPIC's last entry; `TpRteAtWake` the raw
  redirection entry; `TpUserWakes` counts trackpad wakes; `UserWakeSource`
  of the last user wake: 1 keyboard, 2 trackpad, 3 both.

A keyboard or trackpad wake should show in `pmset -g log` as `Wake from Deep Idle … due to
…/User` (the part after `/` is the root domain's `Wake Type`), with no
`DarkWake` line before it. With `-diwnofullwake` (the earlier behavior) it
shows as `DarkWake to FullWake from Deep Idle … due to UserActivity Assertion`
after a second key. RTC, maintenance and network wakes must still show `DarkWake`.

When testing, make sure nothing denies system sleep
(`pmset -g assertions | grep -i deny`): with such an assertion (Internet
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
