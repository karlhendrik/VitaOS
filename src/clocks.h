#ifndef HOME_CLOCKS_H
#define HOME_CLOCKS_H

/* CPU and GPU clocks: high (ARM 444, bus 222, GPU 222, Xbar 166) while
 * starting up, playing a video or installing; the system defaults (ARM 333,
 * GPU 111) otherwise. Safe from any thread. */
void clocks_init(void);         /* first thing in main(): goes high */
void clocks_boot_done(void);    /* the first screen is up: back to normal */
void clocks_video(int on);      /* the main loop, every frame: a video plays */
void clocks_work_begin(void);   /* heavy work on any thread (unzip, install) */
void clocks_work_end(void);
int clocks_high(void);          /* 1 while the high clocks are set */
void clocks_idle(int on);       /* Home idle (the 30 fps path): GPU 41 */
void clocks_guard(int on);      /* battery hot (powerlog.c): stock clocks, never high, until cleared */

#endif
