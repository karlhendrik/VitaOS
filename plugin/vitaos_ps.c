/* vitaos_ps: PS returns to VitaOS, the way HOME does on a Switch.
 *
 * VitaOS holds the system's PS lock so the shell leaves PS alone, but a real
 * press never reaches an app's own controller reads. SceShell still sees it,
 * and so does this plugin, loaded into SceShell by taiHEN:
 *
 *     *main
 *     ur0:tai/vitaos_ps.suprx
 *
 * On a PS press while VitaOS is running it leaves VitaOS a note
 * (ux0:data/arcadehub/ps.tap), which VitaOS picks up within a third of a
 * second.
 *
 * 1.1 (2026-09-26): and when a game ends (closed from LiveArea, crashed, or
 * quit by itself), VitaOS comes back about 1.5 s later instead of leaving the
 * player on LiveArea. It only ever launches VitaOS, and only when no app is
 * running at all: a game suspended behind LiveArea (PS pressed) has not ended,
 * and VitaOS suspended there (its "system home" path) means the player chose
 * LiveArea. ux0:data/arcadehub/return.off turns it off. On a Vita with the
 * agent bridge, the bridge does this job and the plugin stands aside.
 *
 * 1.3 (2026-09-27): and the Vita starts in VitaOS (see boot_start).
 *
 * 1.4 (2026-11): PS keeps working when another plugin rewrites controller
 * timestamps; VitaOS 1.9 installs and updates this file from Settings.
 *
 * 1.5 (2026-11): a short log of what happened at power-on (boot_log).
 *
 * 1.9-local (2026-12-03), from the Ghidra review (research vita-3, R1-R5):
 *  - (tried and reverted in 1.9a: URI flags 0x20000. On the first boot with
 *    it the first launch did not show within 2.5 s, the retry started VitaOS
 *    at 15.3 s and VitaOS was gone again soon after, without a crash dump.
 *    1.9a showed the same with 0xFFFFF: the cause is the retry below landing
 *    on a slow first launch, so 0x20000 itself is untested, not refuted.)
 *  - 1.9b: at power-on the repeat launch waits 5 s instead of 2.5 s.
 *  - return_tick: the agent bridge is looked up once; confirm.req is only
 *    stat'ed while VitaOS is up or when a new game appears; 1 Hz instead of
 *    4 Hz while no game is armed, so no card I/O at all while a game runs;
 *  - threads sleep in slices of 100 ms or less and check `running`;
 *    module_stop waits for them and cancels the unload if one is still busy;
 *  - the boot gate waits for NPXS10079 (LiveArea) in the running list plus
 *    1 s instead of scanning the module list; the 1.6 recorder is only built
 *    with -DVITAOS_PS_RECORDER=1;
 *  - only the boot thread writes boot.log; times in it are about-ms.
 * Unchanged: the 8 s floor, the 15 s fallback, the died-in-launch latch,
 * never launching over a running app, boot.off. */
#ifndef VITAOS_PS_RECORDER
#define VITAOS_PS_RECORDER 0
#endif
#define VITAOS_PS_VERSION "1.9b-local"
#include <taihen.h>
#include <psp2/ctrl.h>
#include <psp2/appmgr.h>
#include <psp2/io/fcntl.h>
#include <psp2/io/stat.h>
#include <psp2/kernel/clib.h>
#include <psp2/kernel/modulemgr.h>
#include <psp2/kernel/threadmgr.h>

static volatile int running = 1;
static SceUID thread = -1;

/* R2: never sleep longer than 100 ms at a time, so module_stop is answered
 * quickly. Returns 0 once the plugin is being stopped. */
static int nap(unsigned int ms) {
    while (ms && running) {
        unsigned int step = ms > 100 ? 100 : ms;
        sceKernelDelayThread(step * 1000);
        ms -= step;
    }
    return running;
}

static int app_running(const char *tid) {
    SceUID id = -1;
    return sceAppMgrGetIdByName(&id, tid) >= 0 && id > 0;
}

static int vitaos_running(void) {
    return app_running("VITAOS001") || app_running("MVZA00010");   /* the developer's build */
}

static int is_home(const char *t) {
    return !sceClibStrncmp(t, "VITAOS001", 9) || !sceClibStrncmp(t, "MVZA00010", 9);
}

static int file_exists(const char *p) {
    SceIoStat st;
    return sceIoGetstat(p, &st) >= 0;
}

/* ---------- return to VitaOS when a game ends ---------- */

#define TICK_MS 250
static char armed[16];                /* title ID of the game whose end brings VitaOS back */
static SceUID armed_pid;
static int gone_ticks;

/* The non-system app the shell lists as running: 1 with its title ID and pid.
 * *home is set if VitaOS is among them. */
static int running_game(char *tid, SceUID *pid, int *home) {
    SceInt32 ids[8];
    int n = sceAppMgrGetRunningAppIdListForShell(ids, 8), found = 0;
    *home = 0;
    for (int i = 0; i < n && i < 8; ++i) {
        SceUID p = sceAppMgrGetProcessIdByAppIdForShell(ids[i]);
        char name[32];
        sceClibMemset(name, 0, sizeof(name));
        if (p <= 0 || sceAppMgrGetNameById(p, name) < 0 || !name[0]) continue;
        if (!sceClibStrncmp(name, "NPXS", 4)) continue;               /* Settings, Music: not games */
        if (is_home(name)) { *home = 1; continue; }
        sceClibStrncpy(tid, name, 15);
        tid[15] = 0;
        *pid = p;
        found = 1;
    }
    return found;
}

/* A game suspended behind LiveArea can be missing from the running list (seen
 * 2026-09-24), so an armed game has ended only when neither its title ID nor
 * its pid resolves. A false "alive" only keeps VitaOS away. */
static int still_alive(const char *tid, SceUID pid) {
    char name[32];
    if (app_running(tid)) return 1;
    return pid > 0 && sceAppMgrGetNameById(pid, name) >= 0;
}

/* The agent bridge (developer Vitas) returns to Home itself. R1: looked up
 * once; it is a *main plugin, loaded with this one when SceShell starts, so it
 * cannot appear later without a reboot. */
static volatile int bridge_state = -1;
static int bridge_loaded(void) {
    if (bridge_state < 0) {
        tai_module_info_t info;
        sceClibMemset(&info, 0, sizeof(info));
        info.size = sizeof(info);
        bridge_state = taiGetModuleInfo("VitaAgentBridge", &info) >= 0;
    }
    return bridge_state;
}

static const char *home_tid(void) {
    if (file_exists("ux0:app/VITAOS001/eboot.bin")) return "VITAOS001";
    if (file_exists("ux0:app/MVZA00010/eboot.bin")) return "MVZA00010";
    return 0;
}

/* The first URI launch after a game exits often only opens the target's
 * LiveArea page; a second one starts it (learned on the agent bridge,
 * 2026-09-19). Stops as soon as VitaOS, or anything else, is running. */
static void boot_log(const char *what, const char *tid, int v, int fresh);
/* 0x20000 ("start directly, no LiveArea page", mkd-ps5shell) was tried in 1.9
 * and failed at power-on on this console (2026-12-03): keep 0xFFFFF, proven
 * on 12 of 12 boots. at_boot: called from boot_start, the only thread that
 * logs (R5). */
#define LAUNCH_FLAGS 0xFFFFF
static void launch_home(const char *home, int at_boot) {
    char uri[48];
    sceClibSnprintf(uri, sizeof(uri), "psgm:play?titleid=%s", home);
    for (int attempt = 0; attempt < 2 && running; ++attempt) {
        if (!app_running(home)) {
            int rc = sceAppMgrLaunchAppByUri(LAUNCH_FLAGS, uri);
            /* Local 1.6: written at once, so a boot that dies right after the
             * call still leaves the code behind. */
            if (at_boot) boot_log(attempt ? "launch rc (2nd)" : "launch rc", 0, rc, 0);
        }
        /* 1.8a: at power-on the launch takes 1.5 to 1.8 s to show up (measured
         * 2026-12-01), so give the first call 2.5 s before repeating it.
         * 1.9b: 5 s. On 2026-12-03 it took 2.8 s; the repeat at 2.5 s landed
         * while VitaOS was still starting, and VitaOS went away again (twice:
         * once for good, once to come back seconds later). */
        for (int i = 0; i < (attempt ? 20 : (at_boot ? 20 : 6)) && running; ++i) {
            if (!nap(TICK_MS)) return;
            char t[16];
            SceUID p;
            int h;
            if (app_running(home) || running_game(t, &p, &h)) return;
        }
    }
}

/* 1.2: back to wherever the game was started from. VitaOS marks its own
 * launches (confirm.req, written just before it launches a game); a game
 * started from its bubble ends on LiveArea as it always did. With no bridge
 * to consume the flag, the plugin takes it itself. */
#define LAUNCH_FLAG "ux0:data/arcadehub/confirm.req"
static SceUInt64 home_launch_at;
static int armed_from_home;

/* R1: VitaOS writes the flag just before it launches a game, so it can only
 * exist while VitaOS is up or when a new game has just appeared. No stat at
 * all while an armed game runs. */
static void take_launch_flag(void) {
    if (!bridge_loaded() && file_exists(LAUNCH_FLAG)) {
        home_launch_at = sceKernelGetSystemTimeWide();
        sceIoRemove(LAUNCH_FLAG);
    }
}

static void return_tick(void) {
    char tid[16];
    SceUID pid = -1;
    int home;
    int game = running_game(tid, &pid, &home);
    if (home || (game && sceClibStrncmp(armed, tid, 16))) take_launch_flag();
    if (game) {
        if (sceClibStrncmp(armed, tid, 16)) {
            sceClibMemcpy(armed, tid, sizeof(armed));
            armed_from_home = home_launch_at && sceKernelGetSystemTimeWide() - home_launch_at < 90ull * 1000 * 1000;
        }
        armed_pid = pid;
        gone_ticks = 0;
        return;
    }
    if (home) { armed[0] = 0; gone_ticks = 0; return; }     /* VitaOS is up, or the player parked it */
    if (!armed[0]) return;
    if (still_alive(armed, armed_pid)) { gone_ticks = 0; return; }
    /* 1.5 s with nothing running; RetroFlow's PSP launcher hands over to
     * Adrenaline, so give that one longer. */
    int settle = sceClibStrncmp(armed, "RETROLNCR", 9) ? 6 : 24;
    if (++gone_ticks < settle) return;
    armed[0] = 0;
    gone_ticks = 0;
    const char *h = home_tid();
    if (!h || !armed_from_home || file_exists("ux0:data/arcadehub/return.off") || bridge_loaded()) return;
    launch_home(h, 0);
}

static int watch(SceSize args, void *argp) {
    (void)args; (void)argp;
    unsigned int was = 0, loops = 0;
    SceUInt64 last_ts = 0;
    SceCtrlData pads[16];
    while (running) {
        sceKernelDelayThread(50 * 1000);
        /* R1: every 250 ms while a game is armed (its end is timed in these
         * ticks), else once a second. */
        if (++loops >= (armed[0] ? TICK_MS / 50 : 1000 / 50)) { loops = 0; return_tick(); }
        int n = sceCtrlPeekBufferPositive2(0, pads, 16);
        if (n <= 0) continue;
        unsigned int down = 0;
        int fresh = 0;
        for (int i = 0; i < n; ++i) {
            if (pads[i].timeStamp <= last_ts) continue;
            last_ts = pads[i].timeStamp;
            down |= pads[i].buttons & 0x10000;
            fresh = 1;
        }
        /* 1.4: timestamps that stop moving forward (another controller plugin
         * rewriting them) must not make PS go dead: use the newest sample. */
        if (!fresh) {
            if (pads[n - 1].timeStamp < last_ts) last_ts = pads[n - 1].timeStamp;
            down = pads[n - 1].buttons & 0x10000;
        }
        if (down && !was && vitaos_running()) {
            SceUID fd = sceIoOpen("ux0:data/arcadehub/ps.tap", SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0666);
            if (fd >= 0) { sceIoWrite(fd, "1", 1); sceIoClose(fd); }
        }
        was = pads[n - 1].buttons & 0x10000;
    }
    return sceKernelExitDeleteThread(0);
}

/* ---------- 1.3: start in VitaOS ----------
 * About 15 s after the Vita starts (the shell has settled), open VitaOS, so the
 * bubbles are only ever seen by choice. Retries for two minutes: a launch
 * behind the lock screen, or one that stops on VitaOS's LiveArea page, does
 * not always take the first time. Off with ux0:data/arcadehub/user/boot.off
 * (Settings > VitaOS > Start at boot); holding L at power-on skips every
 * plugin, this one included. Never over an app that is already running. */
#define BOOT_OFF "ux0:data/arcadehub/user/boot.off"
static SceUID boot_thread = -1;

/* 1.5: what happened at power-on, in ux0:data/arcadehub/boot.log (the last
 * boot only, a few short lines with roughly the seconds since the system started
 * (microseconds >> 20: no 64-bit division without the C runtime)). 1.9: about-ms
 * (microseconds >> 10, 1.024 ms), the unit the 1.6 recorder used. When
 * "it did not open at power-on" is reported, this says why: switched off,
 * something else already running, or the launches not taking. */
#define BOOT_LOG "ux0:data/arcadehub/boot.log"
static void boot_log(const char *what, const char *tid, int v, int fresh) {
    char line[96];
    int n = sceClibSnprintf(line, sizeof(line), "%6u ms  %s %s %08X\n",
                            (unsigned int)(sceKernelGetSystemTimeWide() >> 10), what, tid ? tid : "-", v);
    SceUID fd = sceIoOpen(BOOT_LOG, SCE_O_WRONLY | SCE_O_CREAT | (fresh ? SCE_O_TRUNC : SCE_O_APPEND), 0666);
    if (fd >= 0) { sceIoWrite(fd, line, n); sceIoClose(fd); }
}

/* Local change (not upstream): the wait before the first launch is read from
 * ux0:data/arcadehub/user/boot_delay.txt (whole seconds, 8 to 30). Without the
 * file the original 15 s applies, so removing the file restores stock timing.
 * A short wait shortens how long Sony's home screen shows before VitaOS. */
#define BOOT_DELAY_FILE "ux0:data/arcadehub/user/boot_delay.txt"
/* 1.8: the file may say "auto" instead of a number. Then there is no fixed
 * floor: VitaOS is launched one second after the ready sign (see the gate in
 * boot_start). Returns 0 for auto. If an auto boot dies in the launch, the
 * latch writes "8" back into the file, so auto can cost one failed boot only. */
static int boot_delay_s(void) {
    char b[8];
    sceClibMemset(b, 0, sizeof(b));
    SceUID fd = sceIoOpen(BOOT_DELAY_FILE, SCE_O_RDONLY, 0);
    if (fd < 0) return 15;
    int n = sceIoRead(fd, b, sizeof(b) - 1);
    sceIoClose(fd);
    if (n >= 4 && !sceClibStrncmp(b, "auto", 4)) return 0;
    int v = 0, digits = 0;
    for (int i = 0; i < n && b[i] >= '0' && b[i] <= '9'; ++i) { v = v * 10 + (b[i] - '0'); ++digits; }
    if (!digits) return 15;
    if (v < 8) v = 8;          /* 4 s killed the boot on 2026-11-30: never under 8 */
    if (v > 30) v = 30;
    return v;
}

static unsigned int now_ms(void) { return (unsigned int)(sceKernelGetSystemTimeWide() >> 10); }

/* 1.9 gate (R4): LiveArea (NPXS10079) in the shell's running list, the same
 * sign AutoBoot waits for. One list call per 100 ms instead of a module scan. */
static int livearea_up(void) {
    SceInt32 ids[8];
    int n = sceAppMgrGetRunningAppIdListForShell(ids, 8);
    for (int i = 0; i < n && i < 8; ++i) {
        SceUID p = sceAppMgrGetProcessIdByAppIdForShell(ids[i]);
        char name[32];
        sceClibMemset(name, 0, sizeof(name));
        if (p > 0 && sceAppMgrGetNameById(p, name) >= 0 && !sceClibStrncmp(name, "NPXS10079", 9)) return 1;
    }
    return 0;
}

#if VITAOS_PS_RECORDER
/* ---------- local 1.6: passive boot recorder (debug builds only) ----------
 * Nothing here changes when VitaOS starts. It only writes down, with a time
 * in about-milliseconds (microseconds >> 10), the first moment each app shows
 * up in the shell's running list, so a later build can wait for a real
 * "shell is ready" sign instead of a fixed number of seconds. It uses only
 * the calls return_tick() already makes four times a second from load. */
static char probe_seen[10][12];
static int probe_seen_n, probe_count_logged;
static void probe(void) {
    SceInt32 ids[8];
    int n = sceAppMgrGetRunningAppIdListForShell(ids, 8);
    if (n > 0 && !probe_count_logged) { probe_count_logged = 1; boot_log("probe: list not empty at ~ms", 0, (int)now_ms(), 0); }
    for (int i = 0; i < n && i < 8; ++i) {
        SceUID p = sceAppMgrGetProcessIdByAppIdForShell(ids[i]);
        char name[32];
        sceClibMemset(name, 0, sizeof(name));
        if (p <= 0 || sceAppMgrGetNameById(p, name) < 0 || !name[0]) continue;
        name[11] = 0;
        int known = 0;
        for (int k = 0; k < probe_seen_n; ++k) if (!sceClibStrncmp(probe_seen[k], name, 12)) known = 1;
        if (known || probe_seen_n >= 10) continue;
        sceClibMemcpy(probe_seen[probe_seen_n++], name, 12);
        boot_log("probe: first seen at ~ms", name, (int)now_ms(), 0);
    }
}

/* 1.6b: which modules SceShell loads, and when. Kept in memory and written
 * once at the end to boot-probe.log, so the recorder adds no file traffic to
 * the boot it is measuring. Passive: two read-only module-manager calls. */
#define PROBE_LOG "ux0:data/arcadehub/boot-probe.log"
static char pbuf[7000];
static int pbuf_n;
static void pnote(const char *what, const char *name, int v) {
    if (pbuf_n > (int)sizeof(pbuf) - 80) return;
    pbuf_n += sceClibSnprintf(pbuf + pbuf_n, 79, "%6u ms  %s %s %d\n", now_ms(), what, name ? name : "-", v);
}
static SceUID mod_prev[192];
static int mod_prev_n = -1;
static void probe_modules(void) {
    static SceUID ids[192];
    static SceKernelModuleInfo info;
    SceSize num = 192;
    if (sceKernelGetModuleList(0xFF, ids, &num) < 0) return;
    if ((int)num == mod_prev_n) return;
    int first = mod_prev_n < 0;
    if (first) pnote("modules at first look", 0, (int)num);
    for (SceSize i = 0; i < num; ++i) {
        int old = 0;
        for (int k = 0; k < mod_prev_n; ++k) if (mod_prev[k] == ids[i]) { old = 1; break; }
        if (old) continue;
        sceClibMemset(&info, 0, sizeof(info));
        info.size = sizeof(info);
        if (sceKernelGetModuleInfo(ids[i], &info) < 0) sceClibSnprintf(info.module_name, 8, "?");
        info.module_name[27] = 0;
        if (!first) pnote("loaded", info.module_name, (int)num);
    }
    mod_prev_n = (int)num > 192 ? 192 : (int)num;
    sceClibMemcpy(mod_prev, ids, mod_prev_n * sizeof(SceUID));
}
static void probe_flush(void) {
    SceUID fd = sceIoOpen(PROBE_LOG, SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0666);
    if (fd >= 0) { sceIoWrite(fd, pbuf, pbuf_n); sceIoClose(fd); }
}
#else
#define probe() ((void)0)
#define probe_modules() ((void)0)
#define pnote(a, b, c) ((void)0)
#endif

static int contains(const char *hay, int n, const char *needle) {
    int m = 0;
    while (needle[m]) ++m;
    for (int i = 0; i + m <= n; ++i) if (!sceClibMemcmp(hay + i, needle, m)) return 1;
    return 0;
}

/* Safety latch: 1 when the previous power-on wrote "launching" and then
 * nothing that says how the launch ended, i.e. the console died in it. Must
 * be read before this boot truncates the log. */
static int last_boot_died_in_launch(void) {
    static char prev[3072];
    SceUID fd = sceIoOpen(BOOT_LOG, SCE_O_RDONLY, 0);
    if (fd < 0) return 0;
    int n = sceIoRead(fd, prev, sizeof(prev));
    sceIoClose(fd);
    if (n <= 0) return 0;
    return contains(prev, n, "launching") && !contains(prev, n, "VitaOS is up") && !contains(prev, n, "did not take");
}

static int boot_start(SceSize args, void *argp) {
    (void)args; (void)argp;
    SceUInt64 loaded_at = sceKernelGetSystemTimeWide();
    int latched = last_boot_died_in_launch();
    boot_log("plugin " VITAOS_PS_VERSION " loaded", 0, 0, 1);
    int delay_s = boot_delay_s();
    int autom = delay_s == 0;
    if (latched) {
        boot_log("last boot died in the launch: stock 15 s this time", 0, 0, 0);
        if (autom) {
            SceUID fd = sceIoOpen(BOOT_DELAY_FILE, SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0666);
            if (fd >= 0) { sceIoWrite(fd, "8\n", 2); sceIoClose(fd); }
            boot_log("auto mode switched off: boot_delay.txt set to 8", 0, 0, 0);
        }
        delay_s = 15;
        autom = 0;
    }
    int fast = delay_s < 15;                 /* tuned: retry sooner and more often */
    if (autom) boot_log("first launch: auto, 1 s after the ready sign", 0, 0, 0);
    else boot_log("first launch after (s, hex):", 0, delay_s, 0);
    /* 1.7 gate: launch when BOTH the floor has passed (boot_delay.txt, never
     * under 8 s, 15 s after a boot that died) AND LiveArea has been up for a
     * full second. If the sign never comes, launch at the stock 15 s as the
     * official plugin would. So this is never earlier than the fixed wait it
     * replaces; it is only later when the shell is slow. 1.9: the sign is
     * NPXS10079 in the running list (R4), checked every 100 ms. */
    int ready_ticks = 0, gate = 0;
    unsigned int seen_ms = 0;
    while (running) {
        SceUInt64 since = sceKernelGetSystemTimeWide() - loaded_at;
        probe();
        probe_modules();
        if (ready_ticks || livearea_up()) {
            if (!ready_ticks) seen_ms = now_ms();
            ++ready_ticks;
        }
        if (since >= (SceUInt64)delay_s * 1000 * 1000 && ready_ticks > 10) { gate = 1; break; }
        if (since >= 15ull * 1000 * 1000) { gate = 2; break; }
        sceKernelDelayThread(100 * 1000);
    }
    if (seen_ms) boot_log("LiveArea (NPXS10079) first seen at ~ms", 0, (int)seen_ms, 0);
    if (gate == 1) boot_log("gate open: LiveArea ready + floor, ready ticks:", 0, ready_ticks, 0);
    else if (gate == 2) boot_log("gate: no ready sign, stock 15 s timing", 0, ready_ticks, 0);
    for (int attempt = 0; attempt < (fast ? 40 : 12) && running; ++attempt) {
        char t[16] = "";
        SceUID p = -1;
        int h_up = 0;
        if (file_exists(BOOT_OFF)) { boot_log("off in Settings", 0, attempt, 0); break; }
        if (vitaos_running()) { boot_log("VitaOS already running", 0, attempt, 0); break; }
        if (running_game(t, &p, &h_up)) { boot_log("another app is running:", t, attempt, 0); break; }
        if (bridge_loaded()) { boot_log("agent bridge loaded: it opens Home itself", 0, attempt, 0); break; }
        const char *h = home_tid();
        if (!h) {
            /* early in a fast boot the card may not answer yet: retry for 40 s */
            if (fast && (sceKernelGetSystemTimeWide() >> 20) < 40) { nap(1000); continue; }
            boot_log("VitaOS is not installed", 0, attempt, 0);
            break;
        }
        boot_log("launching", h, attempt, 0);
        pnote("launching", h, attempt);
        launch_home(h, 1);
        if (vitaos_running()) {
            boot_log("VitaOS is up:", app_running("VITAOS001") ? "VITAOS001" : "MVZA00010", attempt, 0);
            /* 1.9a: did it stay? (1.9's 0x20000 launch came up and went away) */
            if (nap(5000)) boot_log("VitaOS still running 5 s later (1 = yes):", 0, vitaos_running(), 0);
            break;
        }
        if (running_game(t, &p, &h_up)) boot_log("launch did not take; now running:", t, attempt, 0);
        else boot_log("launch did not take (lock screen?)", 0, attempt, 0);
        nap((fast ? 2 : 10) * 1000);
    }
#if VITAOS_PS_RECORDER
    pnote("launch loop ended", 0, 0);
    for (int i = 0; i < 50 && running; ++i) { probe(); probe_modules(); sceKernelDelayThread(100 * 1000); }   /* 5 s more */
    probe_flush();
    boot_log("probe: done at ~ms", 0, (int)now_ms(), 0);
#endif
    return sceKernelExitDeleteThread(0);
}

void _start() __attribute__((weak, alias("module_start")));
int module_start(SceSize args, void *argp) {
    (void)args; (void)argp;
    thread = sceKernelCreateThread("vitaos_ps", watch, 0x10000100, 0x2000, 0, 0, NULL);
    if (thread >= 0) sceKernelStartThread(thread, 0, NULL);
    boot_thread = sceKernelCreateThread("vitaos_boot", boot_start, 0x10000100, 0x4000, 0, 0, NULL);
    if (boot_thread >= 0) sceKernelStartThread(boot_thread, 0, NULL);
    return SCE_KERNEL_START_SUCCESS;
}

/* R2: every sleep is 100 ms or less, so both threads end well within 2 s.
 * If one has not (stuck in a system call), refuse the unload instead of
 * freeing code it will return into. */
int module_stop(SceSize args, void *argp) {
    (void)args; (void)argp;
    running = 0;
    int busy = 0;
    if (thread >= 0) { SceUInt timeout = 2000 * 1000; if (sceKernelWaitThreadEnd(thread, NULL, &timeout) < 0) busy = 1; }
    if (boot_thread >= 0) { SceUInt timeout = 2000 * 1000; if (sceKernelWaitThreadEnd(boot_thread, NULL, &timeout) < 0) busy = 1; }
    return busy ? SCE_KERNEL_STOP_CANCEL : SCE_KERNEL_STOP_SUCCESS;
}
