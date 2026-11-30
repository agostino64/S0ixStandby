# Optional power-button wake from Deep Idle

Use this SSDT on a system that already enters Deep Idle and needs its
**ACPI control-method power button** to wake it through an embedded controller
(EC) event. The supplied AML targets the **Dell Latitude 3420** with the
firmware path and GPE verified below. Leave the table disabled when the
button already wakes the system.

## How it works

The firmware exposes `\_SB.PBTN` as a `PNP0C0C` device and supplies its
standard `_PRW` wake method. On the tested Dell, macOS reports that method's
GPE (general-purpose event) as `0x18`.

`SSDT-PBTN-PRW0` adds a `PRW0` package to the same device. AppleACPIPlatform
uses this additional object to arm a GPE for S0 wake and exposes it in
IORegistry as `acpi-wake-s0-gpe`. The supplied package uses the EC event
`0x6E` and `0x03` as the second element of the wake package.
AppleACPIPlatform still obtains the firmware wake GPE from `_PRW`.

See the [ACPI description of _PRW](https://uefi.org/specs/ACPI/6.5_A/07_Power_and_Performance_Mgmt.html#prw-power-resources-for-wake)
and [the AppleACPIPlatform wake investigation](https://github.com/b00t0x/WhateverXe/issues/80).

## Hardware coverage

| System | Evidence |
| --- | --- |
| Dell Latitude 3420, Tiger Lake-U, BIOS 1.50.0 | On macOS Tahoe 26.7.3 (25G342), IORegistry showed `acpi-wake-gpe = 24` and `acpi-wake-s0-gpe = 110` on `PBTN`. Three short Deep Idle tests on AC with the SSDT loaded recorded a `PBTN` wake. |
| Dell G15 5530 | The linked investigation demonstrated the `PRW0` mechanism for lid wake. The Latitude power-button AML is validated on the Latitude model above. |
| HP EliteBook 840 G8 | The project observed power-button wake through the ACPI fixed feature. That path uses `PM1_EN.PWRBTN_EN` and does not require this SSDT. |

The same symptom can have different causes. This example covers firmware
with a `PNP0C0C` control-method button, a working `_PRW`, and an EC event
that can wake the machine from S0. Other firmware revisions or platforms
need their own ACPI evidence and wake test.

## Install or adapt

1. Check `Power button` in `bash macos/s0ix-status.sh`. For a fixed-feature
   button, check `PM1_EN during halt` and the existing `-s0ixpwrbtnwake`
   option instead. For this SSDT, confirm that macOS selects sleep type 7.
2. Use your machine's DSDT and SSDTs to find the `PNP0C0C` device and its
   full path. Verify that it has `_PRW` and that no table already defines
   `PRW0` at that path. Use the existing firmware object if one is present.
3. Check the EC's `_GPE` and confirm that it carries the button event.
   `EC wake` in `s0ix-status.sh` shows the EC GPE that S0ixStandby found.
   The button's ACPI event handler or a sleep/wake trace can establish the
   link between the button and that event. Some firmware routes the button
   differently even when the EC has the same GPE number.
4. For another matching machine, edit both paths in `External` and `Scope`
   and replace `0x6E` with the verified GPE. Compile the edited DSL with
   `iasl`. This template uses an integer GPE in the FADT GPE block. A
   block-device or GPIO wake package requires firmware-specific analysis.

   ```sh
   mkdir -p build/acpi
   iasl -p build/acpi/SSDT-PBTN-PRW0 acpi/SSDT-PBTN-PRW0.dsl
   ```

5. Add the resulting AML to `EFI/OC/ACPI/` and enable its entry in
   `ACPI > Add` on a test OpenCore EFI used to boot macOS. To revert,
   disable that entry and reboot.

## Verify wake

On the Latitude, the following query should show the two GPE properties
after reboot. Use the actual ACPI device name on another machine.

```sh
ioreg -p IOACPIPlane -r -n PBTN -l -w0 | grep 'acpi-wake-.*gpe'
```

Confirm that `acpi-wake-s0-gpe` shows the intended GPE in decimal and
`acpi-wake-gpe` still shows the firmware value. Let the machine enter
Deep Idle, then press the power button briefly. Check `pmset -g log` for
`Wake from Deep Idle` and a `PBTN` wake reason. Test on battery and on AC
before keeping the SSDT enabled. An EC GPE can also carry lid, charging,
or other EC events, so check for additional DarkWakes during a longer test.
