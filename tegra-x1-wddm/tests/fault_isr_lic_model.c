/* SPDX-License-Identifier: MIT
 * Real-WDK fault ISR fixture. Normal RAM lacks the Tegra write-one aliases.
 * Substitute only those aliases on the explicitly registered LIC aperture.
 */
#include "../windows/fault_isr.h"

static PULONG lic;
static BOOLEAN drop_set, drop_clear;
BOOLEAN TgTestDropNextFirClear;

void TgTestFaultLic(PULONG registers, BOOLEAN ignore_set, BOOLEAN ignore_clear)
{
    lic = registers;
    drop_set = ignore_set;
    drop_clear = ignore_clear;
}

static void write_fault_register(PULONG reg, ULONG value)
{
    WRITE_REGISTER_ULONG(reg, value);
    if (lic) {
        if (reg == lic + 16 / 4 && !drop_set)
            lic[12 / 4] |= value;
        else if (reg == lic + 20 / 4 && !drop_clear)
            lic[12 / 4] &= ~value;
        else if (reg == lic + 8 / 4) {
            if (!TgTestDropNextFirClear)
                lic[0] &= ~value;
            TgTestDropNextFirClear = FALSE;
        }
    }
}

#undef WRITE_REGISTER_ULONG
#define WRITE_REGISTER_ULONG(reg, value) write_fault_register((reg), (value))
#include "../windows/fault_isr.c"
