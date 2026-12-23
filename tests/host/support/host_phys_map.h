#ifndef LEBIRUN_HOST_PHYS_MAP_H
#define LEBIRUN_HOST_PHYS_MAP_H

#include <lebirun/mem_map.h>
#include "host_irq.h"

extern unsigned char host_phys_memory[];

#undef KERNEL_VMA
#define KERNEL_VMA ((uintptr_t)host_phys_memory)

#endif
