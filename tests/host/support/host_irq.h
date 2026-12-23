#ifndef LEBIRUN_HOST_IRQ_H
#define LEBIRUN_HOST_IRQ_H

__asm__(".macro cli\n\tnop\n.endm\n"
        ".macro sti\n\tnop\n.endm\n");

#endif
