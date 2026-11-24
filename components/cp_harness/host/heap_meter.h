/*
 * Test-only cJSON allocation meter: installs cJSON hooks that track bytes currently requested, the
 * high-water mark and the number of live blocks. (Process-global by nature of cJSON_InitHooks; test
 * binaries only - the harness core itself has no globals.)
 */
#ifndef CPH_HEAP_METER_H
#define CPH_HEAP_METER_H

#include <stddef.h>

void heap_meter_install(void);
void heap_meter_reset_peak(void);
size_t heap_meter_current(void);
size_t heap_meter_peak(void);
size_t heap_meter_live_blocks(void);
/* Makes the n-th following allocation (1-based) fail; 0 disables. Used for OOM-path tests. */
void heap_meter_fail_after(size_t n);

#endif
