#ifndef KERNEL_SMP_H
#define KERNEL_SMP_H

#include <stdint.h>
#include <lebirun/registers.h>

#define LAPIC_REG_ID        0x020
#define LAPIC_REG_VER       0x030
#define LAPIC_REG_TPR       0x080
#define LAPIC_REG_EOI       0x0B0
#define LAPIC_REG_SVR       0x0F0
#define LAPIC_REG_ESR       0x280
#define LAPIC_REG_ICR_LO    0x300
#define LAPIC_REG_ICR_HI    0x310
#define LAPIC_REG_TIMER     0x320
#define LAPIC_REG_TIMER_ICR 0x380
#define LAPIC_REG_TIMER_CCR 0x390
#define LAPIC_REG_TIMER_DCR 0x3E0

#define LAPIC_SVR_ENABLE    0x100
#define LAPIC_TIMER_PERIODIC 0x20000
#define LAPIC_TIMER_MASKED   0x10000

#define IOAPIC_REG_ID       0x00
#define IOAPIC_REG_VER      0x01
#define IOAPIC_REG_REDTBL   0x10

#define ICR_INIT            0x00000500
#define ICR_STARTUP          0x00000600
#define ICR_LEVEL_ASSERT    0x00004000
#define ICR_LEVEL_DEASSERT  0x00000000
#define ICR_DELIVERY_STATUS 0x00001000

typedef struct task task_t;

typedef struct cpu_info {
    struct cpu_info *self;
    uint64_t lapic_id;
    uint64_t processor_id;
    int active;
    int bsp;
    void *gdt;
    void *tss;
    void *kernel_stack;
    task_t *running_task;
    registers_t *idle_frame;
    uint64_t irq_cr3;
    int scheduler_lock_depth;
    uint64_t sched_saved_rflags;
    volatile int schedule_force;
    uint64_t user_ticks;
    uint64_t system_ticks;
    uint64_t idle_ticks;
    uint64_t nr_running;
    uint64_t vruntime_min;
    uint64_t tlb_request;
    uint64_t tlb_ack;
    task_t *switching_task;
    int wake_pending;
    int tick_stopped;
    uint64_t tick_stop_tick;
    task_t *rq_head;
    task_t *rq_tail;
    uint8_t *fault_stack;
    uint8_t *nmi_stack;
    char vendor[13];
    uint32_t cpu_signature;
} cpu_info_t;

extern volatile uint32_t *lapic_base;
extern volatile uint32_t *ioapic_base;
extern cpu_info_t *cpus;
extern int cpu_count;
extern volatile int cpus_booted;
extern volatile int smp_percpu_irq_ready;

void smp_init(void);
void lapic_init(void);
void lapic_eoi(void);
uint64_t lapic_get_id(void);
void lapic_send_ipi(uint64_t apic_id, uint64_t vector);
void ioapic_init(void);
void ioapic_route_irq(uint8_t irq, uint8_t vector, uint64_t dest_apic_id);
void ioapic_mask_irq(uint8_t irq);
void smp_start_aps(void);
int smp_processor_id(void);
void lapic_timer_init(uint64_t freq_hz);
void smp_tick_stop(void);
uint64_t smp_tick_restart(cpu_info_t *cpu);
int smp_tick_due(void);
void smp_tick_rearm(void);
void smp_tick_resume(void);
void smp_tick_idle(void);
void smp_cpu_idle(void);
void smp_tick_deadline(uint64_t deadline);
cpu_info_t *smp_this_cpu(void);
int smp_is_bsp(void);
void smp_tlb_flush_all(void);
int smp_tlb_flush_all_sync(void);
int smp_tlb_flush_sync(uint64_t pml4);
void smp_tlb_flush_ack(void);
void smp_tlb_flush_poll(void);
void smp_enable_scheduling(void);
int smp_scheduling_enabled(void);
task_t *smp_current_task_safe(void);
void smp_stop_other_cpus(void);

#define IPI_TLB_FLUSH_VECTOR 49
#define IPI_WAKE_VECTOR 50

#endif
