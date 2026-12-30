/* * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * *
 *   Mupen64plus - vi_controller.c                                         *
 *   Mupen64Plus homepage: https://mupen64plus.org/                        *
 *   Copyright (C) 2014 Bobby Smiles                                       *
 *                                                                         *
 *   This program is free software; you can redistribute it and/or modify  *
 *   it under the terms of the GNU General Public License as published by  *
 *   the Free Software Foundation; either version 2 of the License, or     *
 *   (at your option) any later version.                                   *
 *                                                                         *
 *   This program is distributed in the hope that it will be useful,       *
 *   but WITHOUT ANY WARRANTY; without even the implied warranty of        *
 *   MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the         *
 *   GNU General Public License for more details.                          *
 *                                                                         *
 *   You should have received a copy of the GNU General Public License     *
 *   along with this program; if not, write to the                         *
 *   Free Software Foundation, Inc.,                                       *
 *   51 Franklin Street, Fifth Floor, Boston, MA 02110-1301, USA.          *
 * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * */

#include "vi_controller.h"

#include <string.h>

#include "api/m64p_types.h"
#include "device/memory/memory.h"
#include "device/r4300/r4300_core.h"
#include "device/rcp/mi/mi_controller.h"
#include "main/main.h"
#include <stdio.h>
#include "device/rcp/rdp/rdp_core.h"
#include "device/rcp/rsp/rsp_core.h"
#include "device/r4300/interrupt.h"
#include "plugin/plugin.h"
#include <mupen64plus-next_common.h>

unsigned int vi_clock_from_tv_standard(m64p_system_type tv_standard)
{
    switch(tv_standard)
    {
    case SYSTEM_PAL:
        return 49656530;
    case SYSTEM_MPAL:
        return 48628316;
    case SYSTEM_NTSC:
    default:
        return 48681812;
    }
}

unsigned int vi_expected_refresh_rate_from_tv_standard(m64p_system_type tv_standard)
{
    switch (tv_standard)
    {
    case SYSTEM_PAL:
        return 50;
    case SYSTEM_NTSC:
    case SYSTEM_MPAL:
    default:
        return 60;
    }
}

void set_vi_vertical_interrupt(struct vi_controller* vi)
{
    if (!get_event(&vi->mi->r4300->cp0.q, VI_INT) && (vi->regs[VI_V_INTR_REG] < vi->regs[VI_V_SYNC_REG]))
    {
        cp0_update_count(vi->mi->r4300);
        add_interrupt_event(&vi->mi->r4300->cp0, VI_INT, vi->delay);
    }
}

void init_vi(struct vi_controller* vi, unsigned int clock, unsigned int expected_refresh_rate,
             struct mi_controller* mi, struct rdp_core* dp)
{
    vi->clock = clock;
    vi->expected_refresh_rate = expected_refresh_rate;
    vi->mi = mi;
    vi->dp = dp;
}

void poweron_vi(struct vi_controller* vi)
{
    memset(vi->regs, 0, VI_REGS_COUNT*sizeof(uint32_t));
    vi->field = 0;
    if(!CountPerScanlineOverride) {
        vi->delay = 0;
        vi->count_per_scanline = 0;
    } else {
        vi->delay = 5000;
        vi->count_per_scanline = CountPerScanlineOverride;
    }
}

void read_vi_regs(void* opaque, uint32_t address, uint32_t* value)
{
    struct vi_controller* vi = (struct vi_controller*)opaque;
    uint32_t reg = vi_reg(address);
    const uint32_t* cp0_regs = r4300_cp0_regs(&vi->mi->r4300->cp0);

    if (reg == VI_CURRENT_REG)
    {
        uint32_t* next_vi = get_event(&vi->mi->r4300->cp0.q, VI_INT);
        if (next_vi != NULL) {
            cp0_update_count(vi->mi->r4300);
            vi->regs[VI_CURRENT_REG] = (vi->delay - (*next_vi - cp0_regs[CP0_COUNT_REG])) / vi->count_per_scanline;

            /* wrap around VI_CURRENT_REG if needed */
            if (vi->regs[VI_CURRENT_REG] >= vi->regs[VI_V_SYNC_REG])
                vi->regs[VI_CURRENT_REG] -= vi->regs[VI_V_SYNC_REG];
        }

        /* update current field */
        vi->regs[VI_CURRENT_REG] = (vi->regs[VI_CURRENT_REG] & (~1)) | vi->field;
    }

    if (reg < VI_REGS_COUNT)
    {
        *value = vi->regs[reg];
    }
}

void write_vi_regs(void* opaque, uint32_t address, uint32_t value, uint32_t mask)
{
    struct vi_controller* vi = (struct vi_controller*)opaque;
    uint32_t reg = vi_reg(address);

    switch(reg)
    {
    case VI_STATUS_REG:
        if ((vi->regs[VI_STATUS_REG] & mask) != (value & mask))
        {
            masked_write(&vi->regs[VI_STATUS_REG], value, mask);
            gfx.viStatusChanged();
        }
        return;

    case VI_WIDTH_REG:
        if ((vi->regs[VI_WIDTH_REG] & mask) != (value & mask))
        {
            masked_write(&vi->regs[VI_WIDTH_REG], value, mask);
            gfx.viWidthChanged();
        }
        return;

    case VI_CURRENT_REG:
        clear_rcp_interrupt(vi->mi, MI_INTR_VI);
        return;

    case VI_V_SYNC_REG:
        if ((vi->regs[VI_V_SYNC_REG] & mask) != (value & mask))
        {
            masked_write(&vi->regs[VI_V_SYNC_REG], value, mask);
            if(!CountPerScanlineOverride) {
                vi->count_per_scanline = (vi->clock / vi->expected_refresh_rate) / (vi->regs[VI_V_SYNC_REG] + 1);
            } else {
                vi->count_per_scanline = CountPerScanlineOverride;
            }
            vi->delay = (vi->regs[VI_V_SYNC_REG] + 1) * vi->count_per_scanline;
            set_vi_vertical_interrupt(vi);
        }
        return;

    case VI_V_INTR_REG:
        masked_write(&vi->regs[VI_V_INTR_REG], value, mask);
        set_vi_vertical_interrupt(vi);
        return;
    }

    if (reg < VI_REGS_COUNT)
    {
        masked_write(&vi->regs[reg], value, mask);
    }
}

/* If no VI register has changed, UpdateScreen would only show the same frame again, so don't wait
 * for the graphics thread. At most 3 times in a row, to still notice frames drawn by the CPU. */
int pow2_vi_ausgelassen;
static unsigned vn_weg;   /* skipped updates in a row */
static int pow2_vi_gleich;   /* same registers as on the last VI */
extern unsigned long long pow2_dlz_ges __attribute__((weak)), pow2_vn_dl __attribute__((weak));
extern void pow2_vn_alt_weg(void) __attribute__((weak));
int pow2_vn_spaeter;   /* do the swap of this VI after showing the pending frame (libretro.c) */
extern int pow2_glf_vi_still(void) __attribute__((weak)); extern int pow2_glf_vi_nach(void) __attribute__((weak));
static int vi_still(struct vi_controller* vi)
{
    static uint32_t alt[VI_REGS_COUNT];
    static unsigned folge;
    int k, gleich = 1;
    for (k = 0; k < VI_REGS_COUNT; k++) if (k != VI_CURRENT_REG && alt[k] != vi->regs[k]) { gleich = 0; break; }
    pow2_vi_gleich = gleich;
    pow2_vi_ausgelassen = gleich && folge < 3 && pow2_glf_vi_still && pow2_glf_vi_still();
    if (pow2_vi_ausgelassen) { folge++; }
    else { folge = 0; memcpy(alt, vi->regs, sizeof alt); }
    return pow2_vi_ausgelassen;
}
/* Every finished list allows one change of the origin. With double buffers the swap comes one VI
 * after the list and still counts, the second field of an interlaced frame doesn't. */
static uint32_t vn_org_letzt = 0xffffffffu; static unsigned long long vn_verbr;
static int vn_guthaben(void)
{
    const unsigned long long d = &pow2_dlz_ges ? pow2_dlz_ges : 0;
    if (!&pow2_dlz_ges) return 1;
    if (vn_verbr + 2 < d) vn_verbr = d - 2; else if (vn_verbr > d + 1) vn_verbr = d + 1;
    return vn_verbr < d;
}
static void vn_ausgefuehrt(uint32_t org)
{
    vn_weg = 0;
    if (org != vn_org_letzt) {
        vn_verbr++;
        vn_org_letzt = org;
    }
    (void)vn_guthaben();
}
unsigned pow2_vi_lohnz;   /* VIs since the start */
void vi_vertical_interrupt_event(void* opaque)
{
    struct vi_controller* vi = (struct vi_controller*)opaque;
    pow2_vi_lohnz++;
    if (vi->dp->do_on_unfreeze & DELAY_DP_INT)
        vi->dp->do_on_unfreeze |= DELAY_UPDATESCREEN;
    else if (!vi_still(vi))
    {   extern int pow2_glfz_einholen(int, int, struct rdp_core *); extern int pow2_vi_direkt;
        int nach = pow2_glf_vi_nach ? pow2_glf_vi_nach() : 0;
        if (nach == 3) { pow2_glfz_einholen(0, 1, vi->dp); nach = pow2_glf_vi_nach(); }
        if (nach != 1) pow2_glfz_einholen(0, 1, vi->dp);
        /* unchanged, only show the pending frame. At most 3 times in a row, because of frames drawn
         * by the CPU. */
        if (nach) { pow2_vi_ausgelassen = 1; if (nach != 1) {
                
                /* No list finished since the last swap: skip up to 2 VIs, even if the origin
                 * changes (interlaced games change it on every VI). Not after 180 VIs without a
                 * list. */
                static unsigned ohne_;
                const uint32_t org_ = vi->regs[VI_ORIGIN_REG];
                int leer_ = &pow2_dlz_ges && &pow2_vn_dl && pow2_dlz_ges == pow2_vn_dl;
                if (leer_) ohne_++; else ohne_ = 0;
                if ((pow2_vi_gleich && org_ == vn_org_letzt && vn_weg < 3) ||
                    (!vn_guthaben() && vn_weg < 2 && ohne_ < 180)) {
                    vn_weg++;
                } else {
                    vn_ausgefuehrt(org_);
                    pow2_vn_spaeter = 1;
                    if (&pow2_dlz_ges && &pow2_vn_dl)
                        pow2_vn_dl = pow2_dlz_ges;
                }
            } else {
                vn_ausgefuehrt(vi->regs[VI_ORIGIN_REG]);
                if (pow2_vn_alt_weg)
                    pow2_vn_alt_weg();
            }
        } else {
            vn_ausgefuehrt(vi->regs[VI_ORIGIN_REG]);
            if (&pow2_dlz_ges && &pow2_vn_dl)
                pow2_vn_dl = pow2_dlz_ges;
            pow2_vi_direkt = 1;
            gfx.updateScreen();
            pow2_vi_direkt = 0;
        }
    }

    /* allow main module to do things on VI event */
    new_vi();

    /* toggle vi field if in interlaced mode */
    vi->field ^= (vi->regs[VI_STATUS_REG] >> 6) & 0x1;

    /* schedule next vertical interrupt */
    if(CountPerScanlineOverride) {
        if (vi->regs[VI_V_SYNC_REG] == 0)
            vi->delay = 500000;
        else
            vi->delay = (vi->regs[VI_V_SYNC_REG] + 1) * vi->count_per_scanline;
    }

    uint32_t next_vi = *get_event(&vi->mi->r4300->cp0.q, VI_INT) + vi->delay;
    remove_interrupt_event(&vi->mi->r4300->cp0);
    add_interrupt_event_count(&vi->mi->r4300->cp0, VI_INT, next_vi);

    {   /* the yield is stuck for 2 VIs, send the missing SP interrupt */
        extern unsigned pow2_spyw_tot;
        if (pow2_spyw_tot && ++pow2_spyw_tot >= 3) {
            struct rsp_core *sp = vi->dp->sp; const uint32_t st = sp->regs[SP_STATUS_REG];
            const uint32_t need = SP_STATUS_HALT | SP_STATUS_TASKDONE | SP_STATUS_SIG0 | SP_STATUS_INTR_BREAK;
            pow2_spyw_tot = 0;
            if ((st & need) == need && !sp->rsp_task_locked && !(vi->mi->regs[MI_INTR_REG] & MI_INTR_SP) &&
                !get_event(&vi->mi->r4300->cp0.q, SP_INT)) {
                raise_rcp_interrupt(vi->mi, MI_INTR_SP);
            }
        }
    }
    /* trigger interrupt */
    raise_rcp_interrupt(vi->mi, MI_INTR_VI);
}

