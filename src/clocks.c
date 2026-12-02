/* CPU and GPU clocks. The app ran at the system's 333 MHz ARM / 111 MHz GPU
 * all the time; start-up (font parse, catalog, image decode) is CPU-bound,
 * so it runs at 444/222 until the first screen is up, and again while a
 * video plays or a package unzips. Every change goes through apply(), which
 * reads all the reasons under one lock, so the last caller always leaves
 * the right clocks set whatever order threads come in. */
#include <psp2/kernel/threadmgr.h>
#include <psp2/power.h>

#include "clocks.h"

static SceUID lock = -1;
static volatile int booting, video_on, work_n;
static volatile int applied = -1;

static void apply(void) {
    if (lock < 0) return;
    sceKernelWaitSema(lock, 1, NULL);
    int hi = booting || video_on || work_n > 0;
    if (hi != applied) {
        if (hi) {
            scePowerSetArmClockFrequency(444);
            scePowerSetBusClockFrequency(222);
            scePowerSetGpuClockFrequency(222);
            scePowerSetGpuXbarClockFrequency(166);
        } else {                                     /* the system defaults */
            scePowerSetArmClockFrequency(333);
            scePowerSetBusClockFrequency(222);
            scePowerSetGpuClockFrequency(111);
            scePowerSetGpuXbarClockFrequency(111);
        }
        applied = hi;
    }
    sceKernelSignalSema(lock, 1);
}

void clocks_init(void) {
    if (lock < 0) lock = sceKernelCreateSema("clocks", 0, 1, 1, NULL);
    booting = 1;
    apply();
}

void clocks_boot_done(void) { booting = 0; apply(); }

void clocks_video(int on) {
    on = on ? 1 : 0;
    if (on == video_on) return;                      /* called every frame: only changes cost anything */
    video_on = on;
    apply();
}

void clocks_work_begin(void) { __sync_add_and_fetch(&work_n, 1); apply(); }
void clocks_work_end(void) { __sync_sub_and_fetch(&work_n, 1); apply(); }
int clocks_high(void) { return applied == 1; }
