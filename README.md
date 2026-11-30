# S0ixStandby

*(formerly TGLStandby, the working title)*

Real sleep for macOS on laptops whose ACPI S3 is broken or missing: macOS
sleeps in **Deep Idle** (the S0 sleep built into XNU) with the Modern Standby
(S0ix) calls PC firmware expects, instead of S3.

[![build](https://github.com/labrouss/S0ixStandby/actions/workflows/build.yml/badge.svg)](https://github.com/labrouss/S0ixStandby/actions/workflows/build.yml)

**Status: pre-release 0.5.18.** Generic: any Intel laptop with an ACPI LPS0
device (`PNP0D80`); **not AMD** (see [Platform support](#platform-support)). Built and released by GitHub Actions only. First test machine:
HP EliteBook 840 G8 (Tiger Lake), macOS Tahoe 26.7.1, OpenCore 1.0.8.
**Testers with other laptops wanted**, see [Testing](#testing-wanted).

## What works

| | Result on the test machine |
|---|---|
| Sleep | Deep Idle (`IOPMSystemSleepType` 7) from the Apple menu, the power button or idle sleep; session kept (lid: not yet tested) |
| Power | **~0.3–0.5 W** asleep with real SLP_S0 (14.5 h overnight on battery: ~0.8 %/h; Linux s2idle on the same machine: 0.76 W); package C10 99 %; EC in standby (breathing power LED) |
| Wake | Power button, RTC alarms; maintenance dark wakes go back to sleep (11.5 h night, 26 dark wakes, clean; 4 h with acceleration, 5 dark wakes, clean) |
| **Graphics acceleration** *(0.4.0, 0.5.19)* | **WhateverXe acceleration survives sleep** (Tiger Lake Iris Xe, Metal after wake). The iGPU keeps its state in Deep Idle while Apple's driver restarts it as if it had been powered off. With a WhateverXe that keeps the retained state (WhateverXe #203) S0ixStandby leaves the GPU alone; with older builds it resets the GPU at wake. See [Recommended setup](#recommended-setup-tiger-lake--whateverxe) |
| **Real S0ix (SLP_S0)** *(0.5.15)* | **SLP_S0 99.7 %** of a 4 min halt on battery (FINDINGS §14). Two things kept it at 0, both fixed by default now: AppleHPET leaves the stopped HPET's comparators equal to its counter (stalls the PMC before S0i2.0), and Apple16X50Serial keeps the AMT SOL function 00:16.3 in D0 (CSME doesn't power gate). Also confirmed on ADL-P (X1 Yoga Gen 7) and RPL-U (X1 Carbon Gen 11). **S0i3.0** (the deeper substate) on all three with the right opt-ins: TGL `-s0ixishpm`, ADL-P `-s0ixhdapm s0ixhdapg=0 -s0ixishpm`, RPL-U `-s0ixhdapm s0ixhdapg=0` (FINDINGS §15) |
| Reports | Per sleep: SLP_S0 residency, C-states, the PCH blocks still powered (likely SLP_S0 blockers), GPU state |

## Known limitations

| | |
|---|---|
| **Freeze at sleep (TGL framebuffer)** (`GFX0(): Some drivers failed to handle setPowerState`) | Apple's TGL framebuffer (WhateverXe) can hang on the **re-sleep after a long dark wake** (LED steady), also with S0ixStandby disabled ([FINDINGS §12](docs/FINDINGS.md)). Long means ~45 s: every dark wake on AC, and lid/EC dark wakes on battery. RTC dark wakes on battery last 0 s and have never hung. At 100 % on AC it gets much worse: the EC stops charging just short of full and macOS dark-wakes every ~4 min. **On AC use both** `-s0ixacnortc` and, if `s0ix-status.sh` shows `Battery full state = stuck`, [SSDT-BATFULL](docs/BATTERY-FULL.md): the hang became rare (about 1 in 13 AC sleeps), not gone. Not fixed by WhateverXe 0.8.3's `-wex-s0-csb-resync` on TGL. Reproducer (~20 min): lid closed on AC while charging with SSDT-LIDWAKE. Reported to WhateverXe |
| Silent deadlock at sleep (WhateverXe, TGL-H35 report) | Fixed on that machine by a local WhateverXe patch that loads Intel's DMC image (`tgl_dmc_ver2_12`) and re-uploads it at wake ([#3](https://github.com/labrouss/S0ixStandby/issues/3), [WhateverXe #157](https://github.com/b00t0x/WhateverXe/issues/157)). `s0ix-status.sh` shows which DMC image is loaded. Not known to be related to the `GFX0()` hang above |
| External display across Deep Idle (WhateverXe, TGL) | With an HDMI display connected the panel stays dark after wake; the full modeset that would light it hangs the GPU (accelerator side, [WhateverXe #157](https://github.com/b00t0x/WhateverXe/issues/157), [#126](https://github.com/b00t0x/WhateverXe/issues/126)). **Unplug external displays before sleep**; plugging in after the wake works |
| GPU stall while awake (WhateverXe 0.8.x, TGL) | On the 840 G8, `checkGPUProgress` / `GPURestartSkipped` stalls also happen **without any sleep** on WhateverXe 0.8.6 (stock and with the #203 fix): rings idle, completions behind, last context switch `WAIT_ON_SCANLINE`. Not related to S0ix or S0ixStandby (a WhateverXe runtime issue) |
| GPU hangs with hardware video (WhateverXe, TGL) | YouTube/Photo Booth decode hangs the GPU every ~10 s (`GPURestartSignaled`, CCS ring). Removing `AppleIntelTGLGraphicsVADriver.bundle` stops it (software decode, Metal stays). Not related to S0ixStandby |
| Lid wake (HP 840 G8) | Only the power button wakes: the lid is an EC event, the lid device has no `_PRW`, and macOS arms only wake GPEs that come from a `_PRW` (#7). [`acpi/SSDT-LIDWAKE`](acpi/SSDT-LIDWAKE.dsl) adds one and the lid then wakes the machine, but **don't use it on the 840 G8**: some lid/EC wakes become 45 s dark wakes (also on battery), and the re-sleep after one hangs `GFX0()` (on AC after 31 s with the lid closed; on battery overnight, when the lid was opened). `-s0ixecwake` alone doesn't help: its bit is cleared before the halt |
| Rare dark display after wake | Seen twice, not reproducible with the same settings; please report with `macos/wake-report.sh` (use the issue form) |
| Wi-Fi after wake | AirportItlwm reconnects after every wake (it stops the firmware for sleep) |

## How it works

**New here? Read [docs/HOW-IT-WORKS.md](docs/HOW-IT-WORKS.md)**: one page with
a sleep/wake sequence diagram.

| Piece | Role |
|---|---|
| `acpi/SSDT-DEEPIDLE` | Defines `\_SB.LPS0` and `\_GPE.LXEN` (Darwin only). AppleACPIPlatform then publishes `IOPMDeepIdleSupported`, and macOS sleeps with type 7 (Deep Idle, XNU `acpi_idle_kernel()`) instead of ACPI S3 |
| `acpi/SSDT-LIDWAKE` | Experimental, per machine: gives the lid device a `_PRW` on the EC's GPE so opening the lid wakes from Deep Idle. **Not for the HP 840 G8** (lid/EC dark wakes lead to the `GFX0()` hang, on AC and battery); for machines whose graphics driver survives dark-wake re-sleeps |
| `acpi/SSDT-PBTN-PRW0` | Optional, firmware-specific power-button wake through an EC GPE. Tested on the Dell Latitude 3420. See [Power-button wake](docs/PBTN-PRW0.md) for applicability, adaptation and testing. |
| `acpi/SSDT-BATFULL` | Optional, per machine: reports the battery as full when the EC stops charging just short of full on AC, which otherwise makes macOS dark-wake every ~5 min ([BATTERY-FULL](docs/BATTERY-FULL.md)). Needs a `_BST` → `XBST` rename (`tools/find-bst.py`) |
| `S0ixStandby.kext` | Plain IOKit (no Lilu). Matches `PNP0D80`; calls the LPS0 `_DSM` (Intel / Microsoft / AMD) display-off + entry before the CPUs halt and exit + display-on after wake; resets an Intel Gen11/12 iGPU at wake if it kept its state; measures every sleep (SLP_S0 counter from ACPI LPIT, C-state MSRs, PCH power gating) |
| `DeepIdleInputWake.kext` | Optional Lilu companion plugin for waking from Deep Idle with an internal PS/2 keyboard or VoodooI2C HID trackpad. See [DeepIdleInputWake](DeepIdleInputWake/README.md) for requirements and diagnostics. |

## Install (USB-stick EFI first)

1. `SSDT-DEEPIDLE.aml` → `EFI/OC/ACPI/` and `ACPI > Add`.
2. `S0ixStandby.kext` (Release, from the
   [releases](https://github.com/labrouss/S0ixStandby/releases)) →
   `EFI/OC/Kexts/` and `Kernel > Add` (no dependencies, `MinKernel` empty).
3. `sudo pmset -a hibernatemode 0 standby 0 powernap 0 tcpkeepalive 0`.
4. Reboot, then check: `ioreg -rd1 -c IOPMrootDomain | grep DeepIdle` must
   show `IOPMDeepIdleSupported = Yes`; `macos/s0ix-status.sh` shows what the
   kext found and measured.
5. If `s0ix-status.sh` shows `Battery full state = stuck …` on AC, add
   SSDT-BATFULL ([BATTERY-FULL](docs/BATTERY-FULL.md)).

Keep any existing S3 workaround (e.g. a `_S3` → soft-off patch): if macOS
picks S3 instead of Deep Idle, you get the old behaviour.

**Tiger Lake:** spoof the CPUID as **Ice Lake** (`Cpuid1Data`
`E5060700 00000000 00000000 00000000`), not Coffee Lake. With Coffee Lake,
XCPM stops at core C6 in Deep Idle; with Ice Lake it reaches C10
([docs/FINDINGS.md](docs/FINDINGS.md) §5). Check with
`sysctl machdep.xcpm.deep_idle_last_stats`.

**WhateverXe users:** acceleration works across sleep from 0.4.0 on; remove
`-wex-noaccel`.

### Recommended setup (Tiger Lake + WhateverXe)

What the 840 G8 runs for its stable results (20/20 scripted sleep/wake
cycles, 171 dark wakes overnight on AC, 3 h / 6 h / 14.5 h sleeps on battery
with clean wakes):

| | |
|---|---|
| WhateverXe | a build with the retained-CSB fix from [WhateverXe #203](https://github.com/b00t0x/WhateverXe/issues/203) (until it is merged: the fix rebased on 0.8.6, e.g. branch `tgl-s0-csb-89ee0b8-stack` of `labrouss/WhateverXe`), boot-arg `-wex-tgl-s0-csb-resync` |
| S0ixStandby | 0.5.19 or later, defaults (no `-s0ixnogpureset` needed) |
| Other boot-args | `-nodisplaysleepDC6` (WhateverXe); on AC `-s0ixacnortc` optional |
| Check | `s0ix-status.sh`: `WhateverXe retained-GT hook (TGLS0SleepHookRouted): Yes`, after a wake `GPU reset = skipped: WhateverXe keeps the retained GT`, `S0ix (SLP_S0)` ~99 % |

With a WhateverXe without the fix, keep the default GPU reset; that combination
woke fine but could hang `GFX0()` at a later sleep entry. The runtime GPU stall
under *Known limitations* is a WhateverXe issue independent of sleep.

### Platform support

| Platform | Status |
|---|---|
| Intel Tiger Lake (tested), other Intel with LPS0 | supported; the wake-time iGPU reset is on by default on Tiger Lake only. Reports: i7-1185G7 (HP EliteBook 840 G8), i5-11300H / TGL-H35 (MECHREVO Forza 6, internal display, [#3](https://github.com/labrouss/S0ixStandby/issues/3)) |
| Intel Kaby Lake R, Apple graphics (report) | Lenovo Yoga C930-13IKB, i7-8550U, UHD 620 ([#6](https://github.com/labrouss/S0ixStandby/issues/6)), macOS 15.8.3: Deep Idle sleep and wake by power button, keyboard and lid work with no extra flags; hourly dark wakes clean. Battery drain is high (~4.4 %/h) because the package stays in **PC3** for the whole sleep (`Last C-state percent` PC3 = 100 %); the blocker isn't known yet. Lid and keyboard wake arrive as power-button events. The GT reset is off (Gen11/12 only) |
| Intel Alder Lake-P with WhateverXe (report) | Lenovo ThinkBook 14+ 2022, i5-12500H, 8086:46A6 ([#4](https://github.com/labrouss/S0ixStandby/issues/4)): Deep Idle sleep and wake with Metal work using WhateverXe 0.8.3's `-wex-s0-csb-resync` (WhateverXe #117) and **without** `-s0ixgpureset`. Lid wake needed a `_PRW` for `LID0` on the EC GPE (see SSDT-LIDWAKE) |
| Intel Raptor Lake-U, vPro (report) | Lenovo ThinkPad X1 Carbon Gen 11, i7-1365U, 8086:A7A1 ([#13](https://github.com/labrouss/S0ixStandby/issues/13)), WhateverXe: **real SLP_S0 98–99 %** with 0.5.16's defaults (HPET fix, AMT SOL 00:16.3 in D3hot) plus `-s0ixhdapm`, no SSDT or extra kext; without SOL in D3hot SLP_S0 stays 0. The serial port works after wake. **S0i3.0** for all of the SLP_S0 time with `-s0ixhdapm s0ixhdapg=0` (HDA only: this machine has no ISH, so no `-s0ixishpm`); sound works after wake |
| Alder / Raptor Lake package stuck at PC2/PC3 | One known cause: the Intel `_DSM` fn 5 sets the Type-C IOM's DPOF bit, which on some ADL/RPL machines holds the package at PC2/PC3 until a reboot ([FINDINGS §13](docs/FINDINGS.md), #7). Try `s0ixfn=0x198` from a fresh boot, or rename the TCSS SSDT's `DPOF` field. Fixed it on a ThinkPad X1 Yoga Gen 7 (ADL-P), **not** on a ThinkPad E16 Gen 3 (RPL-H), where the PMC counters point to a PCH-side device active during the halt (FINDINGS §13.1). To see which side blocks on your machine, use the PMC telemetry diff in [TESTING.md](docs/TESTING.md#finding-what-blocks-pc10-pmc-telemetry-diff). Tiger Lake isn't affected |
| Intel Ice Lake / Alder Lake / Raptor Lake iGPU | sleep path generic; the iGPU reset stays off unless `-s0ixgpureset` (untested there, e.g. with NootedGreen) |
| **AMD** | **not supported.** XNU's Deep Idle halt (`pmCPUHalt(PM_HALT_SLEEP)`, xnu `osfmk/i386/pmCPU.c`) needs a CPU power-management halt handler (Intel XCPM / AppleIntelCPUPowerManagement); without one it stops the CPU with interrupts off and it never wakes, with or without the `_DSM` calls. Don't install SSDT-DEEPIDLE on AMD. From 0.5.0 the kext detects AMD and stays out of the sleep path |

### Boot-args (all optional)

| Boot-arg | Effect |
|---|---|
| `-s0ixd3` | keep PCI devices that have no macOS driver in D3hot (recommended). A device a third-party kext binds to is skipped: that driver has to manage its link power (e.g. a Realtek card reader with RealtekCardReader keeps the package at PC3, #14) |
| `-s0ixdbg` | verbose log |
| `-s0ixnogpureset` | never reset the iGPU at wake (not needed with a WhateverXe that reports `TGLS0SleepHookRouted`: the reset steps aside by itself) |
| `-s0ixgpureset` | reset the iGPU at Deep Idle wake on Gen11/12 CPUs other than Tiger Lake too (off there by default, untested); also keeps the reset when WhateverXe reports `TGLS0SleepHookRouted` |
| `-s0ixwifipm` | experimental: Wi-Fi PCI function to D3 for sleep through IOPCIFamily (CNVi blocker work) |
| `-s0ixpwrbtnwake` | experimental: if the power button doesn't wake from Deep Idle and `PM1_EN during halt` shows `PWRBTN_EN OFF` with `Power button = fixed feature`, set PWRBTN_EN for the halt (restored right after it) |
| `-s0ixlans0ix` | experimental, implies `-s0ixlanpm`: for the **PCH-integrated Intel I219** (00:1f.6, CNP and newer), also Linux e1000e's **S0ix entry flow** at the sleep action and its exit flow at the wake action: MAC dynamic power gating, mPHY power gating, K1-off, time-sync clock off (`FEXTNVM5/6/7/8/9/12`, `DPGFR`, `CTRL_EXT`), plus on CNP–TGP the PHY steps over MDIC (stay in K1, force SMBus, PLL/serdes off), on ADP and newer with valid ME firmware the `H2ME` DPG request instead. On a Latitude 5420 (TGL, I219-LM) under Linux this flow alone decides whether SLP_S0 is reached (98 % vs 0, [#14](https://github.com/labrouss/S0ixStandby/issues/14)). `LAN PCI power state` shows `S0ix entry done` / `S0ix exit done`. Other NICs: only the `-s0ixlanpm` steps |
| `-s0ixpcidump` | read-only: for every PCI Express function (and, as power state only, every PCI function with power management, e.g. the Type-C xHCI / Thunderbolt DMA at 00:0d.x), ASPM and CLKREQ (`LnkCtl`), LTR enable, L1 PM substates control and LTR max latencies, awake (30 s after boot, refreshed after each wake) and at the Deep Idle sleep action (`PCIe link PM (awake)`, `PCIe link PM at sleep`), to compare with `lspci -vvv` on Linux. On TGL / ADL / RPL also the PMC's per-IP LTR registers right before the halt, decoded as Linux's `pmc_core/ltr_show` (`PMC LTR at halt`, only IPs with an active requirement) |
| `-s0ixl12` | experimental: **PCI-PM L1.2** on root-port links for the Deep Idle halt. macOS never programs L1 PM Substates; a link whose endpoint is in D3hot then stays in L1 with its clock request asserted, which can hold the package in PC3 (an RPL-H NVMe link: PC3 → PC10, ~1.5 W → ~0.3 W package, vikenzo196 in [#7](https://github.com/labrouss/S0ixStandby/issues/7)). For each root port with an endpoint whose both ends support PCI-PM L1.2 and whose endpoint has CLKREQ# enabled: L1SS Control 2 / Control 1 set with Linux's `aspm_calc_l12_info()` values (T_POWER_ON, Common_Mode_Restore, LTR_L1.2 threshold) at the sleep action, **only if the endpoint is in D3hot**, restored at the wake action. Links that already have it are left alone. `PCI-PM L1.2 (sleep)` lists the links and values, `PCI-PM L1.2 last sleep` what was done. Design and values from vikenzo196's S0ixSleep |
| `s0ixltrignore=<mask>` | experimental: OR `<mask>` into the PMC's `LTR_IGNORE` register (PWRM 0x1B0C) for the Deep Idle halt only, restored at wake. The bit number is the index in Linux's `ltr_show` list (e.g. `0x100` = bit 8 = `SOUTHPORT_C` = root ports 00:1d.0–3). For a device that is idle in sleep but latches a short LTR, such as a driverless SD reader ([#9](https://github.com/labrouss/S0ixStandby/issues/9)). Don't use it for a device that is active during sleep. TGL / ADL / RPL only |
| `-s0ixlanpm` | experimental: every wired Ethernet function (PCI class 0x0200, any vendor, onboard or behind a root port) is released for the Deep Idle halt as Linux does at suspend: put into D3hot if its driver left it in D0 (back to D0 at wake), bus mastering off, and on Intel NICs (e1000e/igb/igc family) `CTRL_EXT.DRV_LOAD` cleared; all restored at or after the wake. IntelMausi only sets D3, which can keep `GBE` powered and the package at PC8 ([#14](https://github.com/labrouss/S0ixStandby/issues/14)). `LAN PCI PM` lists the NICs found, `LAN PCI power state` what was done. For the I219's own power gating see `-s0ixlans0ix` |
| `-s0ixishpm` | experimental, for S0i3.0: boots the Intel Integrated Sensor Hub (00:12.0, no macOS driver) once while awake with the minimal Linux `intel-ish-ipc` handshake, and sends the ISHTP suspend / resume messages around each Deep Idle halt, so the ISH power-gates itself (D0i3, PCI stays D0). With `-s0ixhdapm s0ixhdapg=0` this gave **S0i3.0 for 96.5 % of a 60-min sleep** (~0.15 W less than S0i2.0) on an ADL-P X1 Yoga Gen 7 ([#15](https://github.com/labrouss/S0ixStandby/pull/15), brandonedley). Known ISH IDs only (tested: ADL-P 51fc, TGL-LP a0fc); never puts the ISH into D3hot. On the HP 840 G8 (TGL) the ISH alone took S0i3.0 from 0 to 97 % of SLP_S0 (FINDINGS §15). `ISH PCI PM`, `ISH PCI power state`. `s0ixishdelay=<s>` sets the earliest bring-up in seconds of uptime (default 30): some RPL machines wedge the ISH firmware if it is started less than ~240 s after a cold power-on ([#7](https://github.com/labrouss/S0ixStandby/issues/7)) |
| `-s0ixnosold3` | don't touch the AMT Serial-over-LAN function. By default (0.5.15) S0ixStandby puts the Intel serial function at 00:16.3 (vPro machines) into D3hot for the Deep Idle halt and back to D0 at wake: macOS's Apple16X50Serial keeps it in D0, which keeps CSME from power gating, so SLP_S0 stays 0 ([#13](https://github.com/labrouss/S0ixStandby/issues/13), Ivanfangsc). `SOL PCI power state` shows the result. Machines without that function are unaffected |
| `-s0ixnohpetfix` | don't touch the HPET. By default (0.5.15) S0ixStandby clears HPET comparators that equal the stopped HPET counter: AppleHPET leaves them all at 0, and that standing match keeps the PMC from entering S0i2.0, so **SLP_S0 stays 0 at PC10 99 %** ([#11](https://github.com/labrouss/S0ixStandby/pull/11), brandonedley; FINDINGS §14). With this boot-arg the HPET is only read: `HPET comparator fix` shows whether the match is there |
| `-s0ixhdapm` | experimental: during Deep Idle, set the Intel HDA (00:1f.3) clock-gating bits in PCI `CGCTL` (0x48), which AppleHDAController leaves at 0, and restore them at wake. Saved ~0.4–0.6 W of sleep power on the X1 Yoga Gen 7 with audio working ([#10](https://github.com/labrouss/S0ixStandby/pull/10), brandonedley). `s0ixhdacg=0xNNNNNNNN` sets the mask (default `0x00FB09FF`, Linux's value, since 0.5.18; bits 22–23 are needed for S0i3.0); `s0ixhdapg=0xNN` sets PGCTL for the halt (e.g. `0` for HDA power gating, S0i3.0 tests) |
| `-s0ixecwake` | experimental: keep the embedded controller's GPE armed during Deep Idle, so EC events can wake the machine: on many laptops (HP 840 G8 included) **opening the lid** is an EC event (`_Qxx` → `Notify(LID)`), and the lid device has no `_PRW`, so macOS leaves that GPE off and only the power button wakes. Other EC events (battery, AC, thermal) may then cause extra dark wakes: check `EC wakes` and `Last wake source` in `s0ix-status.sh`. `s0ixecgpe=0xNN` sets the EC's GPE number if it isn't found (HP 840 G8: `0x6e`). **HP 840 G8: no lid wake with it** (the lid's EC event is latched during standby but only delivered once the power button wakes the machine); kept for other laptops |
| `s0ixtrace=0xNN` | diagnostic: write a stage code to battery-backed CMOS byte `0xNN` at each sleep/wake step, so after a hang and forced power-off the next boot reports the last step reached (`Sleep trace` in `s0ix-status.sh`). Extended CMOS bank (`0x80`–`0xFF`) only, and only a byte that reads `0x00` (`CMOS bytes reading 0x00` lists them); writing a standard-bank byte caused a BIOS checksum error on the 840 G8. `s0ixtraceset=0xVV` restores a byte. [SLEEP-TRACE](docs/SLEEP-TRACE.md) |
| `-s0ixacnortc` | experimental: **while on AC**, Deep Idle can't be woken by the RTC alarm (no maintenance dark wakes; **recommended on AC** on the 840 G8: avoids the dark-wake re-sleeps that can hang the TGL framebuffer, FINDINGS §12). Power button and lid still wake; timed wakes (`pmset schedule`, `relative wake`) don't fire while plugged in |
| `-s0ixrefclk` | experimental: at a Deep Idle sleep, with the display core already down (DC9), set the PCH display reference clock workaround i915 applies on suspend (`SOUTH_CHICKEN1` bit 7); cleared at wake |
| `-s0ixgpuprobe` | debugging: also probe an idle iGPU and keep the last result in NVRAM (`nvram s0ix-gpu-last`) |
| `-s0ixnodsm` | measure only, never call `_DSM` |
| `s0ixfn=<mask>` | only call the listed `_DSM` functions (debugging) |
| `-s0ixpmcdump` | snapshot the PMC register page at boot and at each halt |
| `-s0ixnocst` | don't read CPU C-state MSRs |
| `-s0ixoff` | don't load |

## Testing wanted

Most useful: **other laptops** with an Intel CPU whose S3 sleep doesn't work
on macOS, and long sleeps. (AMD cannot work, see [Platform support](#platform-support).)

1. Install as above, sleep for 30+ minutes, wake.
2. `sudo bash macos/wake-report.sh`: one report per sleep/wake (panics,
   power log, NVRAM, what the kext measured); identifiers are redacted.
   `sudo bash macos/sleep-power-test.sh` measures watts on battery.
3. Open an issue with the report, the laptop model, CPU and macOS version.
   [docs/TESTING.md](docs/TESTING.md) has the checklist (what to note before
   sleep and on wake).

**Sleep hangs before Deep Idle** (screen off, fan on, `Failure during sleep:
… Some drivers failed to handle setPowerState` after the reboot): that is a
driver failing to power down, before S0ixStandby's part runs; it usually
happens with a fake `_S3` too. To find it, boot once with `io=0x800 keepsyms=1`:
XNU then panics when a driver's `setPowerState` times out, and the panic
report (which survives the forced reboot) names the driver. No panic at all
means a CPU froze outright (often an NVMe/PCIe hang). Also check
`PKG_CST_CONFIG_CONTROL` in `macos/s0ix-status.sh`: a limit below C10 (e.g.
`C0/C1`, set by the firmware's C-state option) prevents any real standby.

**Logs:** the kext keeps its last 40 lines in the `Recent log` property
(`s0ix-status.sh` shows them; `-s0ixdbg` adds the per-sleep detail). It also
calls IOLog, but on macOS 26 that output didn't reach `dmesg` or the unified log.
After a forced power-off the newest entries are usually lost (the log is
written in batches); the kext's ioreg properties reset with the reboot.

## Build

Done by GitHub Actions (artifacts on every push, releases on `v*` tags).
Locally on macOS with Xcode:
```bash
git clone --depth 1 https://github.com/acidanthera/MacKernelSDK
make          # build/Release/S0ixStandby.kext
make DEBUG=1  # build/Debug/S0ixStandby.kext
```

## Why

- S3 resume hangs in HP's firmware, on Linux as well as macOS. The usual
  macOS workaround turns sleep into a clean power-off.
- The same laptop does **perfect Modern Standby on Linux: 0.76 W, 98 % of
  the time in S0ix, clean wake** (see [docs/FINDINGS.md](docs/FINDINGS.md)).
- macOS on Intel does have an S0 sleep path ("Deep Idle", `acpi_idle_kernel`).
  It needs an ACPI opt-in, plus the LPS0 `_DSM` calls PC firmware expects.

## Documents

| File | Contents |
|---|---|
| [docs/HOW-IT-WORKS.md](docs/HOW-IT-WORKS.md) | **Start here:** what the SSDT and the kext do, sleep/wake sequence, reports, boot-args |
| [docs/FINDINGS.md](docs/FINDINGS.md) | Everything measured so far (S3 failure, Linux S0ix, Deep Idle, blockers, the WhateverXe wake fix §9) |
| [docs/TESTING.md](docs/TESTING.md) | Test procedures, wake failure protocol, results log |
| [docs/DESIGN.md](docs/DESIGN.md) | Architecture, hook point, the meter, open questions |
| [docs/PLAN.md](docs/PLAN.md) | Phases with go/no-go criteria |
| [docs/RESEARCH-2A.md](docs/RESEARCH-2A.md) | XNU sleep internals, Deep Idle |
| [docs/HIBERNATION-FALLBACK.md](docs/HIBERNATION-FALLBACK.md) | Parallel track: hibernate-to-disk as a fallback |
| [docs/UPSTREAM-WHATEVERXE.md](docs/UPSTREAM-WHATEVERXE.md) | Report for WhateverXe: why acceleration failed after Deep Idle |
| [CHANGELOG.md](CHANGELOG.md) | Versions |
| `macos/` | `s0ix-status.sh`, `wake-report.sh`, `lpm-status.sh`, `sleep-power-test.sh`, `check-deepidle.sh`, `pmc-dump.sh`, `pmc-sleep-diff.sh` (PMC counters across one sleep), `sleep-loop.sh` (repeated RTC sleeps with a log per round), `s0ix-test.sh` (the usual checks: quick, sleep, batt, night, pci, gpu, stall, wifi) |
| `linux/` | `s2idle-test.sh`, `capture-baseline.sh` (reference measurements under Linux) |
| `S0ixStandby/` | Kext source |
| `tools/` | `privacy-scan.sh` (CI), `redact.sh` (used by the capture scripts), `find-bst.py` (OpenCore `_BST` rename for SSDT-BATFULL), `pmtel.c` (IOReport counter reader, used by `pmc-sleep-diff.sh`) |

## Related

- [WhateverXe](https://github.com/b00t0x/WhateverXe): Intel Xe graphics for
  macOS (acceleration across sleep needs S0ixStandby 0.4.0+ for now).
- Reference implementations: Linux `drivers/acpi/x86/s2idle.c`,
  `drivers/platform/x86/intel/pmc/`, `drivers/gpu/drm/i915/gt/intel_reset.c`.

## Licence

BSD-3-Clause ([LICENSE](LICENSE)). Code derived from Linux would be
GPL-2.0 and must stay out: Linux is used only as documentation of the
hardware behaviour, and the Intel/Microsoft/AMD and ACPI specs as the
source.

## Privacy

Collected data never goes into this repository.

- `.gitignore` excludes baseline archives, reports, panic files, selftest
  logs, `config.plist` and `EFI/`.
- The capture and report scripts run `tools/redact.sh` on their output:
  MAC/IP addresses, e-mails, serial numbers, hardware UUIDs, SMBIOS
  serial/MLB/ROM, user paths and prompts. The ACPI dump always skips MSDM
  (Windows product key).
- `tools/privacy-scan.sh` fails on personal identifiers or forbidden files.
  CI runs it on every push and pull request; run it locally before committing.
- Docs record measurements, not identities: no hostnames, IPs, serials or
  paths.
- Commit with your GitHub `…@users.noreply.github.com` address (GitHub →
  Settings → Emails → "Keep my email addresses private").
