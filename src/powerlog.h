#ifndef HOME_POWERLOG_H
#define HOME_POWERLOG_H

/* Battery and clock log (ux0:data/arcadehub/power.log, every 5 s) and the
 * overclock guard: stock clocks while the battery is hot or heating fast.
 * One low-priority thread; start it once the data folder exists. */
void powerlog_start(void);

#endif
