/* CPU and GPU clocks. The app ran at the system's 333 MHz ARM / 111 MHz GPU
 * all the time; start-up (font parse, catalog, image decode) is CPU-bound,
 * so it runs at 444/222 until the first screen is up, and again while a
 * video plays or a package unzips. Every change goes through apply(), which
 * reads all the reasons under one lock, so the last caller always leaves
 * the right clocks set whatever order threads come in.
 *
 * Two more reasons (2026-12-03, research vita-12):
 *   idle   Home idle (the 30 fps path): GPU 41 MHz, what the system's own
 *          home screen idles at (ARM 333, GPU 41, Xbar 111, bus 222, per
 *          wiki.henkaku.xyz/vita/ScePower "Default (in Shell)").
 *   guard  the battery is hot or heating fast (powerlog.c): never the high
 *          clocks, and the stock ones are set again even if they look set,
 *          in case something else changed them. */
#include <psp2/kernel/threadmgr.h>
#include <psp2/power.h>

#include "clocks.h"

static SceUID lock = -1;
static volatile int booting, video_on, work_n, idle, guard;
static volatile int applied = -1;              /* 0 normal, 1 high, 2 idle */

static void apply(int force) {
    if (lock < 0) return;
    sceKernelWaitSema(lock, 1, NULL);
    int want = (booting || video_on || work_n > 0) && !guard ? 1 : idle ? 2 : 0;
    if (want != applied || force) {
        if (want == 1) {
            scePowerSetArmClockFrequency(444);
            scePowerSetBusClockFrequency(222);
            scePowerSetGpuClockFrequency(222);
            scePowerSetGpuXbarClockFrequency(166);
        } else {                                     /* the system defaults; GPU 41 when idle */
            scePowerSetArmClockFrequency(333);
            scePowerSetBusClockFrequency(222);
            scePowerSetGpuClockFrequency(want == 2 ? 41 : 111);
            scePowerSetGpuXbarClockFrequency(111);
        }
        applied = want;
    }
    sceKernelSignalSema(lock, 1);
}

void clocks_init(void) {
    if (lock < 0) lock = sceKernelCreateSema("clocks", 0, 1, 1, NULL);
    booting = 1;
    apply(0);
}

void clocks_boot_done(void) { booting = 0; apply(0); }

void clocks_video(int on) {
    on = on ? 1 : 0;
    if (on == video_on) return;                      /* called every frame: only changes cost anything */
    video_on = on;
    apply(0);
}

void clocks_work_begin(void) { __sync_add_and_fetch(&work_n, 1); apply(0); }
void clocks_work_end(void) { __sync_sub_and_fetch(&work_n, 1); apply(0); }

void clocks_idle(int on) {
    on = on ? 1 : 0;
    if (on == idle) return;
    idle = on;
    apply(0);
}

void clocks_guard(int on) {
    guard = on ? 1 : 0;
    apply(guard);                                    /* tripping sets the stock clocks again whatever we think is set */
}
int clocks_high(void) { return applied == 1; }
