#include <string.h>
#include <stdint.h>
#include <stddef.h>
#include <lebirun/uaccess.h>
#include <lebirun/tty.h>
#include <lebirun/keyboard.h>
#include <lebirun/console.h>
#include <lebirun/task.h>
#include <lebirun/kernel_syscall.h>
#include <lebirun/io.h>
#include <lebirun/mem_map.h>
#include <lebirun/registers.h>
#include <lebirun/idt.h>
#include <lebirun/vring.h>
#include <lebirun/panic.h>
#include <lebirun/smp.h>
#include <lebirun/pit.h>
#include <lebirun/common.h>
#include <lebirun/kstack.h>
#include <lebirun/debug.h>
#include <lebirun/watchdog.h>

#define IDT_ENOMEM 12

_Static_assert(offsetof(registers_t, int_no) == 160, "interrupt vector offset");
_Static_assert(sizeof(registers_t) == 216, "interrupt frame size");

extern void isr0(void);
extern void isr1(void);
extern void isr2(void);
extern void isr3(void);
extern void isr4(void);
extern void isr5(void);
extern void isr6(void);
extern void isr7(void);
extern void isr8(void);
extern void isr9(void);
extern void isr10(void);
extern void isr11(void);
extern void isr12(void);
extern void isr13(void);
extern void isr14(void);
extern void isr15(void);
extern void isr16(void);
extern void isr17(void);
extern void isr18(void);
extern void isr19(void);
extern void isr20(void);
extern void isr21(void);
extern void isr22(void);
extern void isr23(void);
extern void isr24(void);
extern void isr25(void);
extern void isr26(void);
extern void isr27(void);
extern void isr28(void);
extern void isr29(void);
extern void isr30(void);
extern void isr31(void);
extern void isr32(void);
extern void isr33(void);
extern void isr34(void);
extern void isr35(void);
extern void isr36(void);
extern void isr37(void);
extern void isr38(void);
extern void isr39(void);
extern void isr40(void);
extern void isr41(void);
extern void isr42(void);
extern void isr43(void);
extern void isr44(void);
extern void isr45(void);
extern void isr46(void);
extern void isr47(void);
extern void isr48(void);
extern void isr49(void);
extern void isr50(void);
extern void isr128(void);
extern void isr255(void);

volatile uint64_t tick_count = 0;
volatile uint64_t cpu_user_ticks = 0;
volatile uint64_t cpu_system_ticks = 0;
volatile uint64_t cpu_idle_ticks = 0;

static irq_handler_t *irq_handlers = NULL;
static int irq_handler_capacity = 0;

static int irq_ensure_handlers(int needed) {
    irq_handler_t *new_handlers;

    if (needed <= irq_handler_capacity) return 0;
    new_handlers = (irq_handler_t *)krealloc(
        irq_handlers, (size_t)needed * sizeof(irq_handler_t));
    if (!new_handlers) return -1;
    memset(new_handlers + irq_handler_capacity, 0,
           (size_t)(needed - irq_handler_capacity) * sizeof(irq_handler_t));
    irq_handlers = new_handlers;
    irq_handler_capacity = needed;
    return 0;
}

void irq_register_handler(uint8_t irq, irq_handler_t handler) {
    if (irq_ensure_handlers((int)irq + 1) == 0) {
        irq_handlers[irq] = handler;
    }
}

#define IRQ_DYN_BASE 51
#define IRQ_DYN_END 128

typedef struct {
    void (*handler)(void *);
    void *arg;
} irq_dyn_t;

extern const uint64_t isr_msi_table[];
static irq_dyn_t *irq_dyn;
static int irq_dyn_count;

int irq_alloc_vector(void (*handler)(void *), void *arg) {
    irq_dyn_t *grown;
    uint64_t flags;
    int i;

    if (!handler) return -1;
    __asm__ volatile ("pushfq; popq %0; cli" : "=r"(flags) :: "memory");
    for (i = 0; i < irq_dyn_count && irq_dyn[i].handler; i++) ;
    if (i == irq_dyn_count && i < IRQ_DYN_END - IRQ_DYN_BASE) {
        grown = (irq_dyn_t *)krealloc(irq_dyn, (size_t)(i + 1) * sizeof(*grown));
        if (grown) {
            irq_dyn = grown;
            irq_dyn_count = i + 1;
        }
    }
    if (i < irq_dyn_count) {
        irq_dyn[i].arg = arg;
        __atomic_store_n(&irq_dyn[i].handler, handler, __ATOMIC_RELEASE);
    }
    if (flags & (1ULL << 9)) __asm__ volatile ("sti" ::: "memory");
    return i < irq_dyn_count ? IRQ_DYN_BASE + i : -1;
}

void irq_free_vector(int vector) {
    if (vector >= IRQ_DYN_BASE && vector - IRQ_DYN_BASE < irq_dyn_count)
        __atomic_store_n(&irq_dyn[vector - IRQ_DYN_BASE].handler, NULL,
                         __ATOMIC_RELEASE);
}

void irq_unregister_handler(uint8_t irq) {
    if (irq < irq_handler_capacity && irq_handlers) {
        irq_handlers[irq] = NULL;
    }
}

void irq_unmask(uint8_t irq) {
    uint16_t port;
    uint8_t value;
    if (irq < 8) {
        port = 0x21;
    } else {
        port = 0xA1;
        irq -= 8;
    }
    value = inb(port) & ~(1 << irq);
    outb(port, value);
}

void irq_mask(uint8_t irq) {
    uint16_t port;
    uint8_t value;
    if (irq < 8) {
        port = 0x21;
    } else {
        port = 0xA1;
        irq -= 8;
    }
    value = inb(port) | (1 << irq);
    outb(port, value);
}

static int is_usermode_exception(registers_t *regs) {
    task_t *task;

    if ((regs->cs & 0x3) == 3) return 1;
    task = smp_current_task_safe();
    if (task && task->is_user) {
        if (regs->rip < KERNEL_VMA) return 1;
    }
    return 0;
}

static int task_state_requires_schedule(task_t *task) {
    if (!task) return 0;
    return task->state == TASK_DEAD || task->state == TASK_BLOCKED || task->state == TASK_STOPPED;
}

int task_map_stack_fault(task_t *task, uint64_t fault_addr,
                         uint64_t fault_page) {
    uint64_t new_phys;

    if (fault_addr < USER_STACK_FLOOR || fault_addr >= USER_STACK_TOP) return 0;
    if (!task_memory_allows(task, PAGE_SIZE) ||
        !task_stack_allows(task, PAGE_SIZE)) return 0;
    new_phys = pfa_alloc();
    if (!new_phys) return 0;
    pmm_zero_page_phys(new_phys);
    vmm_map_page_in_pml4(task->pml4_phys, fault_page, new_phys,
                         0x7 | VMM_PTE_NX);
    if (!vmm_get_phys_in_pml4(task->pml4_phys, fault_page)) {
        pfa_free(new_phys);
        return 0;
    }
    task->vm->user_pages_count++;
    task->stack_size += PAGE_SIZE;
    return 1;
}

int task_user_fault_from_interrupt(task_t *task, uint64_t fault_addr,
                                   uint64_t saved_rflags, int write,
                                   int present) {
    int result;

    if (saved_rflags & (1ULL << 9))
        __asm__ volatile ("sti" ::: "memory");
    task_vm_lock(task);
    if (present)
        result = cow_handle_fault(fault_addr, task->pml4_phys) == 1 ||
                 task_handle_file_write_fault(task, fault_addr);
    else
        result = task_handle_file_page_fault(task, fault_addr) ||
                 task_handle_anon_page_fault(task, fault_addr, write) ||
                 task_map_stack_fault(task, fault_addr,
                                      fault_addr & ~(PAGE_SIZE - 1));
    task_vm_unlock(task);
    __asm__ volatile ("cli" ::: "memory");
    return result;
}

registers_t *interrupt_prepare_page_fault(registers_t *regs, uint64_t fault_addr) {
    task_t *task;
    uint64_t base;
    uint64_t top;
    uint64_t stack;
    uint64_t destination;
    uint64_t page;
    uint64_t last_page;
    uint64_t pd;

    task = smp_current_task_safe();
    if (!task || !task->is_user || !task->kernel_stack_base) return regs;
    if ((regs->cs & 3) == 0 && kstack_is_in_region(fault_addr)) return regs;
    kstack_expand_syscall();
    base = (uint64_t)task->kernel_stack_base;
    top = base + task->kernel_stack_size;
    if (top < base || task->kernel_stack_size < sizeof(*regs) + 16)
        kernel_panic("Invalid page-fault task stack", regs);
    stack = top;
    if ((regs->cs & 3) == 0) {
        stack = regs->rsp;
        if (stack < base || stack > top) return regs;
    }
    if (stack < base + sizeof(*regs) + 16)
        kernel_panic("Page-fault task stack overflow", regs);
    destination = (stack - sizeof(*regs)) & ~15ULL;
    if (destination < base + 16)
        kernel_panic("Page-fault task stack overflow", regs);
    pd = vmm_get_kernel_cr3();
    last_page = (destination + sizeof(*regs) - 1) & ~(PAGE_SIZE - 1);
    page = (destination - 8) & ~(PAGE_SIZE - 1);
    for (;;) {
        if (!vmm_get_phys_in_pml4(pd, page) &&
            !kstack_page_fault_handler(page, regs->rip, regs->rsp))
            kernel_panic("Cannot prepare page-fault task stack", regs);
        if (page == last_page) break;
        page += PAGE_SIZE;
    }
    memcpy((void *)destination, regs, sizeof(*regs));
    return (registers_t *)destination;
}

static int smap_fixup(registers_t *regs, uint64_t fault_addr) {
    uint64_t cr3;
    uint64_t flags;

    if (!smap_enabled || (regs->err_code & 0x1D) != 0x1 || (regs->cs & 3) ||
        fault_addr >= KERNEL_VMA || (regs->rflags & (1ULL << 18)))
        return 0;
    cr3 = regs->entry_cr3;
    if (!cr3) __asm__ volatile ("mov %%cr3, %0" : "=r"(cr3));
    flags = vmm_get_flags_in_pml4(cr3 & ~0xFFFULL, fault_addr & ~(PAGE_SIZE - 1));
    if ((flags & (VMM_PTE_PRESENT | VMM_PTE_USER)) !=
        (VMM_PTE_PRESENT | VMM_PTE_USER) ||
        ((regs->err_code & 2) && !(flags & VMM_PTE_WRITE)))
        return 0;
    regs->rflags |= 1ULL << 18;
    return 1;
}

registers_t* interrupt_handler(registers_t* regs, uint64_t fault_addr)
{
    uint64_t previous_ticks;
    uint64_t page_flags;
    uint8_t access_type;
    uint8_t irq;
    int sig;
    int is_bsp;
    int fault_console;
    task_t *fault_task;
    cpu_info_t *cpu_info;
    irq_dyn_t dyn;

    if (regs->int_no >= 32 && smp_percpu_irq_ready) {
        cpu_info = smp_this_cpu();
        previous_ticks = smp_tick_restart(cpu_info);
        if (previous_ticks) {
            __sync_fetch_and_add(&cpu_idle_ticks, previous_ticks);
            cpu_info->idle_ticks += previous_ticks;
        }
    }
    if (regs->int_no >= 32 && regs->int_no != IPI_TLB_FLUSH_VECTOR)
        smp_tlb_flush_poll();
    if (regs->int_no < 32) {
        if (regs->int_no == 14 && !(regs->cs & 3) && fault_addr < KERNEL_VMA &&
            uaccess_fixup(&regs->rip)) return regs;
        if (regs->int_no == 14 && smap_fixup(regs, fault_addr)) return regs;
        if (regs->int_no == 14) {
            access_type = 0;
            if (regs->err_code & 0x2) access_type |= VRING_PERM_WRITE;
            else access_type |= VRING_PERM_READ;
            if (regs->err_code & 0x10) access_type |= VRING_PERM_EXEC;

            if (current_task && current_task->vring_minor != 0 && !current_task->is_user) {
                if (!vring_check_access(current_task->vring_minor, fault_addr, PAGE_SIZE, access_type)) {
                    vring_handle_violation(current_task->vring_minor, fault_addr, access_type);
                    return schedule_from_irq(regs);
                }
            }

            fault_task = task_find_by_pml4(regs->entry_cr3);
            if (fault_task && fault_task->vring_minor != 0 && !fault_task->is_user) {
                if (!vring_check_access(fault_task->vring_minor, fault_addr, PAGE_SIZE, access_type)) {
                    task_set_current(fault_task);
                    vring_handle_violation(fault_task->vring_minor, fault_addr, access_type);
                    return schedule_from_irq(regs);
                }
            }
            
            if (!(regs->err_code & 0x4)) {
                kstack_expand_syscall();
                if (demand_page_fault_handler(fault_addr, regs->err_code)) {
                    return regs;
                }
            }

            {
                if (kstack_page_fault_handler(fault_addr, regs->rip,
                                              regs->rsp)) {
                    return regs;
                }
            }
            
            if (current_kproc &&
                (!current_task || !current_task->is_user) &&
                current_kproc->vring_minor != 0) {
                if (!vring_check_access(current_kproc->vring_minor, fault_addr, PAGE_SIZE, access_type)) {
                    vring_handle_violation(current_kproc->vring_minor, fault_addr, access_type);
                    return schedule_from_irq(regs);
                }
            }
        }

        if (is_usermode_exception(regs) && current_task && current_task->is_user && regs->int_no != 14) {
            sig = 0;
            switch (regs->int_no) {
                case 0:  sig = 8;  break;
                case 1:  sig = 5;  break;
                case 3:  sig = 5;  break;
                case 4:  sig = 8;  break;
                case 5:  sig = 5;  break;
                case 6:  sig = 4;  break;
                case 7:  sig = 8;  break;
                case 8:  sig = 6;  break;
                case 10: sig = 11; break;
                case 11: sig = 11; break;
                case 12: sig = 11; break;
                case 13: sig = 11; break;
                case 16: sig = 8;  break;
                case 19: sig = 8;  break;
                default: sig = 6;  break;
            }
            {
                uint8_t code[8];
                uint64_t cr3;

                cr3 = regs->entry_cr3;
                if (!cr3) __asm__ volatile ("mov %%cr3, %0" : "=r"(cr3));
                memset(code, 0, sizeof(code));
                vmm_read_from_pml4(cr3 & ~0xFFFULL, regs->rip, code,
                                   sizeof(code));
                fault_console = sig == 11 ? current_task->console_id : -1;
                kprint_console_printf(fault_console,
                       "[KERNEL] User exception %d at RIP=0x%016lX sig=%d pid=%d cpu=%d err=0x%lX cr3=0x%lX pml4=0x%lX phys=0x%lX code=%02x %02x %02x %02x %02x %02x %02x %02x\n",
                       regs->int_no, regs->rip, sig, current_task->pid,
                       smp_processor_id(), regs->err_code, cr3,
                       current_task->pml4_phys,
                       vmm_get_phys_in_pml4(cr3 & ~0xFFFULL, regs->rip),
                       code[0], code[1], code[2], code[3], code[4], code[5],
                       code[6], code[7]);
            }
            
            task_user_exception(regs, sig);
            return schedule_from_irq(regs);
        }
        
        if (regs->int_no == 14 && (regs->err_code & 0x7) == 0x7 && current_task && current_task->is_user) {
            if (task_user_fault_from_interrupt(current_task, fault_addr,
                                               regs->rflags, 1, 1))
                return regs;
        }

        if (regs->int_no == 14 && (regs->err_code & 0x4) && current_task && current_task->is_user) {
            uint64_t actual_cr3;
            uint64_t expected_pd;
            uint64_t entry_phys;
            uint64_t fault_page;
            uint64_t phys;
            uint8_t instruction[8] = {0};
            actual_cr3 = regs->entry_cr3;
            if (!actual_cr3) __asm__ ("movq %%cr3, %0" : "=r" (actual_cr3));
            expected_pd = current_task->pml4_phys;
            
            if (actual_cr3 != expected_pd) {
                regs->return_cr3 = expected_pd;
                entry_phys = vmm_get_phys_in_pml4(expected_pd, regs->rip & ~0xFFF);
                if (entry_phys) {
                    return regs;
                }
            }
            
            {
                fault_page = fault_addr & ~(PAGE_SIZE - 1);
                phys = vmm_get_phys_in_pml4(current_task->pml4_phys, fault_page);
                if (phys != 0 && !(regs->err_code & 1)) {
                    page_flags = vmm_get_flags_in_pml4(current_task->pml4_phys,
                                                       fault_page);
                    if ((page_flags & (VMM_PTE_PRESENT | VMM_PTE_USER)) ==
                        (VMM_PTE_PRESENT | VMM_PTE_USER)) {
                        __asm__ volatile ("invlpg (%0)" : :
                                          "r"(fault_page) : "memory");
                        return regs;
                    }
                }
                if (phys == 0 &&
                    task_user_fault_from_interrupt(current_task, fault_addr,
                        regs->rflags, (regs->err_code & 0x2) != 0, 0))
                    return regs;
            }

            if (regs->rflags & (1ULL << 9))
                __asm__ volatile ("sti" ::: "memory");
            task_vm_lock(current_task);
            sig = task_file_mapping_past_eof(current_task, fault_addr) ? 7 : 11;
            task_vm_unlock(current_task);
            __asm__ volatile ("cli" ::: "memory");
            if (sig == 7) {
                task_user_exception(regs, sig);
                return schedule_from_irq(regs);
            }

            fault_console = current_task->console_id;
            kprint_console_printf(fault_console,
                   "SEGV pid=%d cpu=%d task=%s maps=%d addr=0x%lX rip=0x%lX err=0x%lX entry_cr3=0x%lX task_cr3=0x%lX\n",
                   current_task->pid, smp_processor_id(), current_task->name,
                   current_task->vm->file_map_count, fault_addr, regs->rip,
                   regs->err_code, regs->entry_cr3,
                   current_task->pml4_phys);
            entry_phys = vmm_get_phys_in_pml4(actual_cr3 & ~0xFFFULL,
                                              regs->rip);
            if (entry_phys)
                vmm_read_from_pml4(actual_cr3 & ~0xFFFULL, regs->rip,
                                   instruction, sizeof(instruction));
            kprint_console_printf(fault_console,
                   "  PID=%d instruction phys=0x%lX bytes=%02x %02x %02x %02x %02x %02x %02x %02x\n",
                   current_task->pid, entry_phys, instruction[0], instruction[1],
                   instruction[2], instruction[3], instruction[4], instruction[5],
                   instruction[6], instruction[7]);
            kprint_console_printf(fault_console,
                   "  RAX=0x%lX RBX=0x%lX RCX=0x%lX RDX=0x%lX\n",
                   regs->rax, regs->rbx, regs->rcx, regs->rdx);
            kprint_console_printf(fault_console,
                   "  RSI=0x%lX RDI=0x%lX RSP=0x%lX RBP=0x%lX\n",
                   regs->rsi, regs->rdi, regs->rsp, regs->rbp);
            kprint_console_printf(fault_console,
                   "  R8=0x%lX R9=0x%lX R10=0x%lX R11=0x%lX\n",
                   regs->r8, regs->r9, regs->r10, regs->r11);
            kprint_console_printf(fault_console,
                   "  R12=0x%lX R13=0x%lX R14=0x%lX R15=0x%lX\n",
                   regs->r12, regs->r13, regs->r14, regs->r15);
            if (current_task && regs->rsp >= 0x1000 && regs->rsp < KERNEL_VMA) {
                extern void temp_map_raw(uint64_t, uint64_t);
                extern void temp_unmap_raw(uint64_t);
                uint64_t sp_page;
                uint64_t sp_phys;
                sp_page = regs->rsp & ~0xFFFULL;
                sp_phys = vmm_get_phys_in_pml4(current_task->pml4_phys, sp_page);
                if (sp_phys) {
                    uint64_t tv;
                    uint64_t *kp;
                    uint64_t stack_values[16];
                    int si;
                    int stack_count;
                    uint64_t soff;
                    tv = TEMP_SLOT(1);
                    temp_map_raw(tv, sp_phys);
                    soff = regs->rsp - sp_page;
                    kp = (uint64_t *)(tv + soff);
                    for (si = 0; si < 16 && (soff + si * 8) < 4096; si++) {
                        stack_values[si] = kp[si];
                    }
                    stack_count = si;
                    temp_unmap_raw(tv);
                    kprint_console_printf(fault_console, "  Stack:");
                    for (si = 0; si < stack_count; si++)
                        kprint_console_printf(fault_console, " 0x%lX", stack_values[si]);
                    kprint_console_printf(fault_console, "\n");
                }
            }
            task_user_exception(regs, 11);
            return schedule_from_irq(regs);
        }

        if (regs->int_no == 14 && !(regs->err_code & 0x4) && (regs->err_code & 0x3) == 0x3 && current_task && current_task->is_user && current_task->syscall_frame) {
            if (fault_addr < KERNEL_VMA &&
                task_user_fault_from_interrupt(current_task, fault_addr,
                                               regs->rflags, 1, 1))
                return regs;
        }

        if (regs->int_no == 14 && !(regs->err_code & 0x4) && current_task && current_task->is_user && current_task->syscall_frame) {
            uint64_t sc_fault_addr;
            uint64_t sc_fault_page;
            uint64_t sc_phys;
            uint64_t sc_actual_cr3;
            uint64_t sc_expected_pd;

            if (regs->rip < KERNEL_VMA) {
                kernel_panic("Kernel control-flow fault during syscall", regs);
            }

            sc_fault_addr = fault_addr;
            if (sc_fault_addr < KERNEL_VMA) {
                sc_fault_page = sc_fault_addr & ~(PAGE_SIZE - 1);
                sc_expected_pd = current_task->pml4_phys;
                sc_actual_cr3 = regs->entry_cr3;
                if (!sc_actual_cr3) __asm__ volatile ("mov %%cr3, %0" : "=r"(sc_actual_cr3));

                sc_phys = vmm_get_phys_in_pml4(sc_expected_pd, sc_fault_page);
                if ((sc_phys != 0 &&
                     ((regs->err_code & 0x3) != 0x3 ||
                      (vmm_get_flags_in_pml4(sc_expected_pd, sc_fault_page) &
                       VMM_PTE_WRITE))) ||
                    (sc_phys == 0 &&
                     task_user_fault_from_interrupt(current_task, sc_fault_addr,
                        regs->rflags, (regs->err_code & 0x2) != 0, 0))) {
                    if (sc_actual_cr3 != sc_expected_pd) {
                        regs->return_cr3 = sc_expected_pd;
                    } else {
                        __asm__ volatile ("invlpg (%0)" : :
                                          "r"(sc_fault_page) : "memory");
                    }
                    return regs;
                }

                kprint_console_printf(current_task->console_id,
                       "SEGV addr=0x%lX rip=0x%lX err=0x%lX\n",
                       sc_fault_addr, regs->rip, regs->err_code);
                task_exit_deferred(TASK_EXIT_SIGNAL | 11);
                return schedule_from_irq(regs);
            }
        }
        
        printf(">>> INT 0x%lX RIP=0x%lX <<<\n", regs->int_no, regs->rip);
    }

    if (regs->int_no < 32) {
        kernel_panic("CPU Exception", regs);
    } else {
        if (regs->int_no == 255) {
            if (kernel_panic_active()) {
                for (;;) __asm__ volatile ("cli; hlt");
            }
            lapic_eoi();
            return regs;
        }
        if (regs->int_no == 49) {
            smp_tlb_flush_ack();
            lapic_eoi();
            return regs;
        }
        if (regs->int_no == IPI_WAKE_VECTOR) {
            lapic_eoi();
            if (!current_task ||
                (current_task->id == 0 && !current_task->is_user) ||
                task_state_requires_schedule(current_task) ||
                smp_this_cpu()->schedule_force)
                return schedule_from_irq(regs);
            return regs;
        }
        if (regs->int_no == 48) {
            return schedule_from_irq(regs);
        } else if (regs->int_no == 128) {
            uint64_t old_cr3;
            uint64_t new_cr3;
            int did_exec;
            int syscall_interrupts;

            did_exec = 0;
            syscall_interrupts = (regs->rflags & (1 << 9)) != 0;

            if (kstack_prepare_syscall() == 0) {
                if (syscall_interrupts) {
                    __asm__ volatile ("sti" ::: "memory");
                }
                do_syscall(regs);
                __asm__ volatile ("cli" ::: "memory");
                user_access_end();
                kstack_finish_syscall();
            } else {
                regs->rax = -IDT_ENOMEM;
            }

            __asm__ volatile ("cli" ::: "memory");

            if (current_task && current_task->exec_completed) {
                did_exec = 1;
            }

            if (did_exec) {
                
                if (regs->rsp < 0x1000 || regs->rsp >= 0x0000800000000000ULL)
                    task_exit_deferred(TASK_EXIT_SIGNAL | 11);
                
                old_cr3 = 0;
                __asm__ volatile ("mov %%cr3, %0" : "=r"(old_cr3));
                new_cr3 = current_task->pml4_phys;
                
                if (new_cr3 && old_cr3 != new_cr3) {
                    {
                        extern void temp_map_raw(uint64_t, uint64_t);
                        extern void temp_unmap_raw(uint64_t);
                        extern uint64_t boot_pdpt_high[] __attribute__((aligned(4096)));
                        uint64_t ev;
                        uint64_t *ep;
                        uint64_t e511;
                        uint64_t ewant;
                        ev = TEMP_SLOT(0);
                        ewant = ((uint64_t)(uintptr_t)boot_pdpt_high & ~0xFFFULL) | 3;
                        temp_map_raw(ev, new_cr3);
                        ep = (uint64_t *)ev;
                        e511 = ep[511];
                        temp_unmap_raw(ev);
                        if ((e511 & 0xFFFFFFFFF000ULL) != (ewant & 0xFFFFFFFFF000ULL)) {
                            printf("EXEC-CR3: PML4[511] BAD pid=%d cr3=0x%lX got=0x%lX want=0x%lX\n",
                                   current_task->id, new_cr3, e511, ewant);
                            __asm__ volatile ("cli; hlt");
                        }
                    }
                    __asm__ volatile ("mov %0, %%cr3" : : "r"(new_cr3) : "memory");
                }
                if (current_task) {
                    current_task->cr3 = new_cr3;
                }
                regs->entry_cr3 = new_cr3;
                regs->return_cr3 = new_cr3;
                
                exec_cleanup_enqueue(current_task->exec_old_pml4,
                                     current_task->exec_old_pages_count);
                
                current_task->exec_old_pages_count = 0;
                current_task->exec_old_pml4 = 0;
                current_task->exec_completed = 0;
                exec_cleanup_drain();
            }
            
            if (task_state_requires_schedule(current_task)) {
                return schedule_from_irq(regs);
            }

            if (current_task && current_task->is_user && (regs->cs & 0x3) == 0x3) {
                signal_deliver_pending(regs);
                if (task_state_requires_schedule(current_task)) {
                    return schedule_from_irq(regs);
                }
            }

            return regs;
        }

        irq = regs->int_no - 32;
        if (lapic_base) {
            lapic_eoi();
        } else {
            if (irq >= 8) outb(0xA0, 0x20);
            outb(0x20, 0x20);
        }
        
        if (irq == 0) {
            cpu_info = smp_this_cpu();
            is_bsp = cpu_info ? cpu_info->bsp : 1;
            if (is_bsp && !smp_tick_due()) {
                wake_sleeping_tasks_from_irq();
                if (!current_task ||
                    (current_task->id == 0 && !current_task->is_user))
                    regs = schedule_from_irq(regs);
                smp_tick_rearm();
                return regs;
            }
            if (current_task) {
                if (current_task->id == 0 && !current_task->is_user) {
                    __sync_fetch_and_add(&cpu_idle_ticks, 1);
                    if (cpu_info) cpu_info->idle_ticks++;
                } else if (regs->cs & 0x3) {
                    current_task->utime++;
                    __sync_fetch_and_add(&cpu_user_ticks, 1);
                    if (cpu_info) cpu_info->user_ticks++;
                } else {
                    current_task->stime++;
                    __sync_fetch_and_add(&cpu_system_ticks, 1);
                    if (cpu_info) cpu_info->system_ticks++;
                }
            } else {
                __sync_fetch_and_add(&cpu_idle_ticks, 1);
                if (cpu_info) cpu_info->idle_ticks++;
            }

            if (is_bsp) {
                watchdog_tick(regs);
                previous_ticks = tick_count;
                pit_advance_ticks();
                if (tick_count - previous_ticks > 1 && (!current_task ||
                    (current_task->id == 0 && !current_task->is_user))) {
                    __sync_fetch_and_add(&cpu_idle_ticks,
                                         tick_count - previous_ticks - 1);
                    if (cpu_info)
                        cpu_info->idle_ticks += tick_count - previous_ticks - 1;
                }
            }

            wake_sleeping_tasks_from_irq();

            if (is_bsp) {
                if ((tick_count >> 7) != (previous_ticks >> 7)) {
                    extern void task_update_cached_stats(void);
                    task_update_cached_stats();
                }

                extern void fb_tick(void);
                fb_tick();
                extern void net_tick(void);
#if CONFIG_DRIVER_NET
                net_tick();
#endif

                extern void kprint_poll(uint64_t max_items);
                kprint_poll(64);

                pit_process_callbacks();
                keyboard_poll();
                keyboard_process_sigint();
            }

            regs = schedule_from_irq(regs);

            if (task_state_requires_schedule(current_task)) {
                regs = schedule_from_irq(regs);
            }

            if (current_task && current_task->is_user && (regs->cs & 0x3) == 0x3) {
                signal_deliver_pending(regs);
                if (task_state_requires_schedule(current_task)) {
                    regs = schedule_from_irq(regs);
                }
            }
            if (!is_bsp && cpu_info && !cpu_info->running_task)
                task_cpu_tick_stop();
            if (is_bsp) smp_tick_rearm();
        } else if (irq == 1) {
            keyboard_handler(regs);
            keyboard_process_sigint();
            if (task_state_requires_schedule(current_task)) {
                regs = schedule_from_irq(regs);
            }
        } else if (regs->int_no >= IRQ_DYN_BASE &&
                   regs->int_no - IRQ_DYN_BASE < (uint64_t)irq_dyn_count) {
            dyn = irq_dyn[regs->int_no - IRQ_DYN_BASE];
            if (dyn.handler) dyn.handler(dyn.arg);
            if (!current_task ||
                (current_task->id == 0 && !current_task->is_user) ||
                task_state_requires_schedule(current_task))
                return schedule_from_irq(regs);
        } else if (irq_handlers && irq < irq_handler_capacity && irq_handlers[irq]) {
            irq_handlers[irq](regs);
        }
    }

    return regs;
}

void keyboard_disable(void) {
    uint8_t cmd_byte;

    outb(0x64, 0x20);
    cmd_byte = inb(0x60);
    cmd_byte &= ~0x01;
    outb(0x64, 0x60);
    outb(0x60, cmd_byte);
    terminal_writestring("Keyboard IRQ disabled.\n");
}

void KERNEL_INIT pic_remap(void)
{
    outb(0x20, 0x11);
    outb(0xA0, 0x11);
    outb(0x21, 0x20);    
    outb(0xA1, 0x28);   
    outb(0x21, 0x04);
    outb(0xA1, 0x02);
    outb(0x21, 0x01);
    outb(0xA1, 0x01);
    outb(0x21, 0xFC);
    outb(0xA1, 0xFF);
}

static struct idt_entry {
    uint16_t offset_lo;
    uint16_t sel;
    uint8_t  ist;
    uint8_t  flags;
    uint16_t offset_mid;
    uint32_t offset_hi;
    uint32_t reserved;
} __attribute__((packed)) idt[256] __attribute__((section(".data")));

static struct {
    uint16_t limit;
    uint64_t base;
} __attribute__((packed)) idtp = { sizeof(idt)-1, 0 };

void KERNEL_EARLY_INIT idt_set_gate(uint8_t n, uintptr_t handler)
{
    idt[n].offset_lo  = handler & 0xFFFF;
    idt[n].offset_mid = (handler >> 16) & 0xFFFF;
    idt[n].offset_hi  = (handler >> 32) & 0xFFFFFFFF;
    idt[n].sel        = 0x08;
    idt[n].ist        = 0;
    idt[n].flags      = 0x8E;
    idt[n].reserved   = 0;
}

void KERNEL_EARLY_INIT idt_set_gate_flags(uint8_t n, uintptr_t handler,
                                          uint8_t flags)
{
    idt[n].offset_lo  = handler & 0xFFFF;
    idt[n].offset_mid = (handler >> 16) & 0xFFFF;
    idt[n].offset_hi  = (handler >> 32) & 0xFFFFFFFF;
    idt[n].sel        = 0x08;
    idt[n].ist        = 0;
    idt[n].flags      = flags;
    idt[n].reserved   = 0;
}

static void KERNEL_EARLY_INIT idt_set_gate_ist(uint8_t n,
                                               uintptr_t handler,
                                               uint8_t ist_index)
{
    idt[n].offset_lo  = handler & 0xFFFF;
    idt[n].offset_mid = (handler >> 16) & 0xFFFF;
    idt[n].offset_hi  = (handler >> 32) & 0xFFFFFFFF;
    idt[n].sel        = 0x08;
    idt[n].ist        = ist_index;
    idt[n].flags      = 0x8E;
    idt[n].reserved   = 0;
}

void KERNEL_EARLY_INIT idt_init(void)
{
    uint8_t i;
    
    idtp.base = (uint64_t)(uintptr_t)&idt[0];

    memset(&idt, 0, sizeof(idt));

    idt_set_gate(0,  (uintptr_t)isr0);
    idt_set_gate(1,  (uintptr_t)isr1);
    idt_set_gate_ist(2,  (uintptr_t)isr2, 2);
    idt_set_gate_flags(3, (uintptr_t)isr3, 0xEE);
    idt_set_gate(4,  (uintptr_t)isr4);
    idt_set_gate(5,  (uintptr_t)isr5);
    idt_set_gate(6,  (uintptr_t)isr6);
    idt_set_gate(7,  (uintptr_t)isr7);
    idt_set_gate_ist(8,  (uintptr_t)isr8, 1);
    idt_set_gate(9,  (uintptr_t)isr9);
    idt_set_gate(10, (uintptr_t)isr10);
    idt_set_gate(11, (uintptr_t)isr11);
    idt_set_gate(12, (uintptr_t)isr12);
    idt_set_gate(13, (uintptr_t)isr13);
    idt_set_gate_ist(14, (uintptr_t)isr14, 1);
    idt_set_gate(15, (uintptr_t)isr15);
    idt_set_gate(16, (uintptr_t)isr16);
    idt_set_gate(17, (uintptr_t)isr17);
    idt_set_gate(18, (uintptr_t)isr18);
    idt_set_gate(19, (uintptr_t)isr19);

    idt_set_gate(20, (uintptr_t)isr20);
    idt_set_gate(21, (uintptr_t)isr21);
    idt_set_gate(22, (uintptr_t)isr22);
    idt_set_gate(23, (uintptr_t)isr23);
    idt_set_gate(24, (uintptr_t)isr24);
    idt_set_gate(25, (uintptr_t)isr25);
    idt_set_gate(26, (uintptr_t)isr26);
    idt_set_gate(27, (uintptr_t)isr27);
    idt_set_gate(28, (uintptr_t)isr28);
    idt_set_gate(29, (uintptr_t)isr29);
    idt_set_gate(30, (uintptr_t)isr30);
    idt_set_gate(31, (uintptr_t)isr31);
    idt_set_gate(32, (uintptr_t)isr32);
    idt_set_gate(33, (uintptr_t)isr33);

    idt_set_gate(34, (uintptr_t)isr34);
    idt_set_gate(35, (uintptr_t)isr35);
    idt_set_gate(36, (uintptr_t)isr36);
    idt_set_gate(37, (uintptr_t)isr37);
    idt_set_gate(38, (uintptr_t)isr38);
    idt_set_gate(39, (uintptr_t)isr39);
    idt_set_gate(40, (uintptr_t)isr40);
    idt_set_gate(41, (uintptr_t)isr41);
    idt_set_gate(42, (uintptr_t)isr42);
    idt_set_gate(43, (uintptr_t)isr43);
    idt_set_gate(44, (uintptr_t)isr44);
    idt_set_gate(45, (uintptr_t)isr45);
    idt_set_gate(46, (uintptr_t)isr46);
    idt_set_gate(47, (uintptr_t)isr47);
    idt_set_gate(48, (uintptr_t)isr48);
    idt_set_gate(49, (uintptr_t)isr49);
    idt_set_gate(IPI_WAKE_VECTOR, (uintptr_t)isr50);
    for (i = IRQ_DYN_BASE; i < IRQ_DYN_END; i++)
        idt_set_gate((uint8_t)i, isr_msi_table[i - IRQ_DYN_BASE]);

    idt_set_gate_flags(128, (uintptr_t)isr128, 0xEE);

    idt_set_gate(255, (uintptr_t)isr255);

    for (i = 0; i < 48; i++) {
        if (idt[i].offset_lo == 0 && idt[i].offset_mid == 0 && idt[i].offset_hi == 0) {
            outb(0x3F8, 'N');
            outb(0x3F8, 'U');
            outb(0x3F8, 'L');
            outb(0x3F8, 'L');
            outb(0x3F8, '\n');
        }
    }

    __asm__ volatile ("lidt %0" : : "m"(idtp) : "memory");
}

void KERNEL_INIT idt_load(void) {
    __asm__ volatile ("lidt %0" : : "m"(idtp) : "memory");
}
