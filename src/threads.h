#ifndef HOME_THREADS_H
#define HOME_THREADS_H

/* Stack for any thread that runs curl + OpenSSL (a TLS handshake, certificate
 * checks, redirects). 32 KB was too tight for some of them; an overflow
 * corrupts whatever sits next to the stack and shows up later as a crash
 * somewhere else entirely (the "end frame" reports of 1.8.4). 128 KB each
 * costs under 1.5 MB in all. */
#define NET_STACK 0x20000

/* Which CPU cores a thread may run on (the last-but-one argument of
 * sceKernelCreateThread). Apps get user cores 0-2 (masks 0x10000, 0x20000,
 * 0x40000); core 3 is refused (0x80028025). With mask 0 the kernel picks a
 * core once and does not move the thread: measured on the Vita, 4 busy
 * threads did 2.03 cores' worth of work (two sat on core 1), 3 pinned to
 * cores 0-2 did 3.13. So every thread names its cores:
 *   CPU_UI      core 1: the main thread (draws every frame), nothing heavy else
 *   CPU_AUDIO   core 0: the mixers, light and high priority, on one steady core
 *   CPU_DECODE  core 2: img_loader, the decodes the screen is waiting on
 *   CPU_WORK    cores 0+2: scans, art, TLS, copies; never the UI core
 *   CPU_ANY     cores 0-2: light threads that mostly wait */
#define CPU_CORE0   0x10000
#define CPU_CORE1   0x20000
#define CPU_CORE2   0x40000
#define CPU_UI      CPU_CORE1
#define CPU_AUDIO   CPU_CORE0
#define CPU_DECODE  CPU_CORE2
#define CPU_WORK    (CPU_CORE0 | CPU_CORE2)
#define CPU_ANY     (CPU_CORE0 | CPU_CORE1 | CPU_CORE2)

#endif
