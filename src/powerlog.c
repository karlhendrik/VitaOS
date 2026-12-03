/* Power and heat log, and the overclock guard (2026-12-03, research vita-12).
 *
 * Every 5 s one line goes to ux0:data/arcadehub/power.log:
 *   t       seconds since VitaOS started
 *   temp    battery temperature, °C x 100. The pack thermistor is the only
 *           temperature the Vita reports (no CPU or GPU sensor), so it is a
 *           slow stand-in for the chip's heat.
 *   mV      battery voltage
 *   mA      battery current (negative while it discharges); "?" if unread
 *   mAh     charge left      pct  charge left, %
 *   chg     1 while charging ac   1 while the charger is in
 *   arm bus gpu xbar   the clocks, MHz
 *   bright  the brightness setting (21-65536)
 * Lines are written in batches every 30 s (at once for a guard event), so the
 * card is not woken every 5 s. Past 256 KB (about 3 hours) the file becomes
 * power.log.1. ux0:data/arcadehub/user/powerlog.off stops the log (checked
 * once a minute); the guard keeps running.
 *
 * Fresh readings: ScePower's battery thread rereads one value per 5 s step,
 * so a value can be a minute old. scePowerBatteryUpdateInfo() only sets an
 * event flag; ScePower then rereads them all at 20 ms steps, about 0.3 s of
 * Syscon reads (3.65 reimplementation, power_battery.c). That is cheap, so it
 * runs before every sample, 0.5 s ahead. Should the call itself ever take
 * over 2 ms, it drops to once a minute.
 *
 * The guard: battery at or over 40 °C, or more than 1 °C warmer than a minute
 * ago, sets the stock clocks (clocks_guard), notes it in power.log and writes
 * ux0:data/arcadehub/thermal_guard.flag for other tools (the GPU test, Steam
 * Link) to check. 40 °C sits under Sony's 42-44 °C charge cut-back (vita-12
 * §3). Under 37 °C and steady again, it lets go and removes the flag. */
#include <stdarg.h>
#include <stdio.h>
#include <psp2/power.h>
#include <psp2/registrymgr.h>
#include <psp2/rtc.h>
#include <psp2/io/fcntl.h>
#include <psp2/io/stat.h>
#include <psp2/kernel/threadmgr.h>
#include <psp2/kernel/processmgr.h>

#include "clocks.h"
#include "threads.h"
#include "powerlog.h"

/* Both are in ScePower_stub but missing from psp2/power.h. GetBatteryElec
 * writes through its pointer: always pass one (the bare call crashes the
 * Vita, VitaToolBox's notes). */
int scePowerGetBatteryElec(int *ma);
int scePowerBatteryUpdateInfo(void);

#define LOG         "ux0:data/arcadehub/power.log"
#define LOG_OLD     "ux0:data/arcadehub/power.log.1"
#define LOG_OFF     "ux0:data/arcadehub/user/powerlog.off"
#define GUARD_FLAG  "ux0:data/arcadehub/thermal_guard.flag"
#define LOG_MAX     (256 * 1024)
#define PERIOD_US   5000000
#define FLUSH_LINES 6                  /* 30 s */

#define GUARD_TEMP   4000              /* °C x 100: trips at 40 °C ... */
#define GUARD_RISE   100               /* ... or warming more than 1 °C a minute */
#define GUARD_CLEAR  3700              /* lets go under 37 °C ... */
#define GUARD_STEADY 50                /* ... warming under 0.5 °C a minute */
#define RISE_N       13                /* samples kept: now and 12 x 5 s back */

static char buf[FLUSH_LINES * 128 + 256];
static int buf_n, buf_lines, log_size = -1, log_on;

static void flush(void) {
    if (!buf_n) return;
    if (log_size < 0) { SceIoStat st; log_size = sceIoGetstat(LOG, &st) >= 0 ? (int)st.st_size : 0; }
    if (log_size + buf_n > LOG_MAX) {                /* keep one old file */
        sceIoRemove(LOG_OLD);
        sceIoRename(LOG, LOG_OLD);
        log_size = 0;
    }
    SceUID fd = sceIoOpen(LOG, SCE_O_WRONLY | SCE_O_CREAT | SCE_O_APPEND, 0666);
    if (fd >= 0) { sceIoWrite(fd, buf, buf_n); sceIoClose(fd); log_size += buf_n; }
    buf_n = buf_lines = 0;
}

static void add(const char *fmt, ...) {
    if (!log_on) return;
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf + buf_n, sizeof(buf) - buf_n, fmt, ap);
    va_end(ap);
    if (n > 0 && buf_n + n < (int)sizeof(buf)) buf_n += n;
    if (++buf_lines >= FLUSH_LINES) flush();
}

static void now_text(char *s, int size) {
    SceDateTime d;
    sceRtcGetCurrentClockLocalTime(&d);
    snprintf(s, size, "%04d-%02d-%02dT%02d:%02d:%02d", d.year, d.month, d.day, d.hour, d.minute, d.second);
}

static void set_log(int on) {
    if (on == log_on) return;
    if (!on) flush();
    log_on = on;
    char when[40];
    now_text(when, sizeof(when));
    add("# VitaOS %s: t temp mV mA mAh pct chg ac arm bus gpu xbar bright\n", when);
}

/* Trip or clear; tells the clocks, the log and the flag file. */
static void guard(int on, int temp, int rise, unsigned int t) {
    clocks_guard(on);
    char when[40];
    now_text(when, sizeof(when));
    if (on) {
        char line[128];
        int n = snprintf(line, sizeof(line), "temp_c100=%d rise_c100_per_min=%d t=%u at=%s\n", temp, rise, t, when);
        SceUID fd = sceIoOpen(GUARD_FLAG, SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0666);
        if (fd >= 0) { sceIoWrite(fd, line, n); sceIoClose(fd); }
    } else sceIoRemove(GUARD_FLAG);
    add("# guard %s at %s: temp %d rise %d/min, clocks %s\n", on ? "tripped" : "cleared", when, temp, rise,
        on ? "back to stock" : "free again");
    flush();
}

static int powerlog_thread(SceSize args, void *argp) {
    (void)args; (void)argp;
    int ring[RISE_N], ri = 0, rn = 0, refresh_every = 1;
    SceIoStat st;
    int tripped = sceIoGetstat(GUARD_FLAG, &st) >= 0;   /* left from last time: stay safe until a reading clears it */
    if (tripped) clocks_guard(1);
    for (unsigned int n = 0;; ++n) {
        SceUInt64 start = sceKernelGetProcessTimeWide();
        if (n % 12 == 0) set_log(sceIoGetstat(LOG_OFF, &st) < 0);
        if (n % refresh_every == 0) {
            scePowerBatteryUpdateInfo();
            if (sceKernelGetProcessTimeWide() - start > 2000) refresh_every = 12;
            sceKernelDelayThread(500000);               /* the fresh scan takes ~0.3 s */
        }
        unsigned int t = (unsigned int)(sceKernelGetProcessTimeWide() / 1000000);
        int temp = scePowerGetBatteryTemp();
        int ma = 0, ma_ok = scePowerGetBatteryElec(&ma) >= 0;
        int bright = -1;
        sceRegMgrGetKeyInt("/CONFIG/DISPLAY", "brightness", &bright);
        char mas[12];
        if (ma_ok) snprintf(mas, sizeof(mas), "%d", ma); else snprintf(mas, sizeof(mas), "?");
        add("%u %d %d %s %d %d %d %d %d %d %d %d %d\n", t, temp, scePowerGetBatteryVolt(), mas,
            scePowerGetBatteryRemainCapacity(), scePowerGetBatteryLifePercent(),
            scePowerIsBatteryCharging() ? 1 : 0, scePowerIsPowerOnline() ? 1 : 0,
            scePowerGetArmClockFrequency(), scePowerGetBusClockFrequency(),
            scePowerGetGpuClockFrequency(), scePowerGetGpuXbarClockFrequency(), bright);

        if (temp > 0 && temp < 10000) {                 /* errors are negative */
            ring[ri] = temp;
            ri = (ri + 1) % RISE_N;
            if (rn < RISE_N) ++rn;
            int rise = rn == RISE_N ? temp - ring[ri] : 0;   /* ring[ri]: the oldest, a minute back */
            if (!tripped && (temp >= GUARD_TEMP || rise > GUARD_RISE)) guard(tripped = 1, temp, rise, t);
            else if (tripped && temp < GUARD_CLEAR && rise < GUARD_STEADY) guard(tripped = 0, temp, rise, t);
        }

        SceUInt64 spent = sceKernelGetProcessTimeWide() - start;
        if (spent < PERIOD_US) sceKernelDelayThread((SceUInt)(PERIOD_US - spent));
    }
    return 0;
}

void powerlog_start(void) {
    /* A step below the library workers; it only waits and reads. */
    SceUID t = sceKernelCreateThread("home_powerlog", powerlog_thread, 0x10000118, 0x4000, 0, CPU_ANY, NULL);
    if (t >= 0) sceKernelStartThread(t, 0, NULL);
}
