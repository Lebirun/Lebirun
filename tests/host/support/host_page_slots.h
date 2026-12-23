#ifndef LEBIRUN_HOST_PAGE_SLOTS_H
#define LEBIRUN_HOST_PAGE_SLOTS_H

#include <lebirun/mem_map.h>
#include "host_irq.h"

extern uint8_t host_temp_pages[TEMP_MAP_PAGES_PER_CPU][PAGE_SIZE];

#undef TEMP_MAP_BASE
#define TEMP_MAP_BASE ((uint64_t)(uintptr_t)host_temp_pages)
#undef TEMP_MAP_END
#define TEMP_MAP_END (TEMP_MAP_BASE + sizeof(host_temp_pages))

__asm__(".macro invlpg address\n\tnop\n.endm\n");

#endif
