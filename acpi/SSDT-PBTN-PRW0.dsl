// SPDX-License-Identifier: BSD-3-Clause
// Optional Deep Idle power-button wake on the Dell Latitude 3420.
// The firmware provides PBTN._PRW. PRW0 adds the EC GPE for macOS S0 wake.
// See docs/PBTN-PRW0.md for the prerequisites and how to adapt the table.
DefinitionBlock ("", "SSDT", 2, "DELL", "PBTNPRW0", 0x00000001)
{
    External (\_SB.PBTN, DeviceObj)

    Scope (\_SB.PBTN)
    {
        Name (PRW0, Package (0x02) { 0x6E, 0x03 })
    }
}
