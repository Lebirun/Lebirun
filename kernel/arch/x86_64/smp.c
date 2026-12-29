#include <lebirun/smp.h>
#include <lebirun/mem_map.h>
#include <lebirun/io.h>
#include <lebirun/common.h>
#include <lebirun/gdt.h>
#include <lebirun/idt.h>
#include <lebirun/kstack.h>
#include <lebirun/task.h>
#include <lebirun/pit.h>
#include <lebirun/timekeeping.h>
#include <lebirun/security.h>
#include <lebirun/vring.h>
#include <lebirun/panic.h>
#include <lebirun/power.h>
#include <lebirun/hpet.h>
#include <stdint.h>
#include <string.h>
#include <stdio.h>

#define LAPIC_VIRT_BASE     0xFFFFFFFFD8001000ULL
#define IOAPIC_VIRT_BASE    0xFFFFFFFFD8000000ULL

#define AP_TRAMPOLINE_PHYS  0x8000u

#define RSDP_SIG "RSD PTR "
#define SMP_IPI_WAIT_SPINS 262144ULL

volatile uint32_t *lapic_base = NULL;
volatile uint32_t *ioapic_base = NULL;
uint32_t lapic_timer_reload = 0;
static int lapic_oneshot;
static uint64_t lapic_tick_ns;
static uint64_t bsp_lapic_id;
static uint64_t bsp_tick_ns;
static uint64_t bsp_armed_ns;
static int bsp_stretched;
static int mwait_hint = -1;

static cpu_info_t cpu_bootstrap[1];
cpu_info_t *cpus = cpu_bootstrap;
int cpu_count = 0;
volatile int cpus_booted = 0;
volatile int smp_percpu_irq_ready = 0;
static volatile int smp_scheduler_ready = 0;
static volatile int smp_gs_ready = 0;
static void smp_set_cpu_base(cpu_info_t *cpu);
static uint64_t smp_tlb_flush_generation;

_Static_assert(__builtin_offsetof(cpu_info_t, irq_cr3) == 72, "irq cr3 offset");
_Static_assert(__builtin_offsetof(cpu_info_t, switching_task) == 160,
               "switching task offset");

static uint64_t lapic_phys = 0xFEE00000u;
static uint64_t ioapic_phys = 0xFEC00000u;
static uint64_t ioapic_gsi_base = 0;
static uint8_t ioapic_max_redir = 0;

typedef struct {
    uint8_t source;
    uint64_t gsi;
    uint16_t flags;
} irq_override_t;

static irq_override_t *irq_overrides;
static int irq_override_count = 0;

extern uint8_t ap_tramp_start[];
extern uint8_t ap_tramp_end[];
extern volatile uint64_t ap_boot_cr3;
extern volatile uint64_t ap_boot_stack;
extern volatile uint32_t ap_boot_flag;
extern volatile uint64_t ap_boot_entry;

static int KERNEL_INIT smp_ensure_cpu_capacity(int needed) {
    cpu_info_t *new_cpus;

    if (needed <= (int)(sizeof(cpu_bootstrap) / sizeof(cpu_bootstrap[0])))
        return 1;
    if (cpus == cpu_bootstrap) {
        new_cpus = (cpu_info_t *)kmalloc(
            (uint64_t)needed * sizeof(cpu_info_t));
        if (new_cpus)
            memcpy(new_cpus, cpu_bootstrap, sizeof(cpu_bootstrap));
    } else {
        new_cpus = (cpu_info_t *)krealloc(
            cpus, (uint64_t)needed * sizeof(cpu_info_t));
    }
    if (!new_cpus) return 0;
    memset(&new_cpus[needed - 1], 0, sizeof(cpu_info_t));
    cpus = new_cpus;
    return 1;
}

static int KERNEL_INIT smp_has_lapic_id(uint64_t lapic_id) {
    int i;

    for (i = 0; i < cpu_count; i++) {
        if (cpus[i].lapic_id == lapic_id) return 1;
    }
    return 0;
}

static void lapic_write(uint32_t reg, uint32_t val) {
    lapic_base[reg / 4] = val;
}

static uint32_t lapic_read(uint32_t reg) {
    return lapic_base[reg / 4];
}

static int smp_init_idle_poll_control(void) {
    uint32_t eax;
    uint32_t ebx;
    uint32_t ecx;
    uint32_t edx;

    eax = 1;
    ecx = 0;
    __asm__ volatile ("cpuid" : "+a"(eax), "=b"(ebx), "+c"(ecx), "=d"(edx));
    if (!(ecx & (1u << 31))) return 0;

    eax = 0x40000000u;
    ecx = 0;
    __asm__ volatile ("cpuid" : "+a"(eax), "=b"(ebx), "+c"(ecx), "=d"(edx));
    if (eax < 0x40000001u || ebx != 0x4B4D564Bu ||
        ecx != 0x564B4D56u || edx != 0x0000004Du) return 0;

    eax = 0x40000001u;
    ecx = 0;
    __asm__ volatile ("cpuid" : "+a"(eax), "=b"(ebx), "+c"(ecx), "=d"(edx));
    if (!(eax & (1u << 12))) return 0;

    __asm__ volatile ("wrmsr" : : "c"(0x4B564D05u), "a"(0u), "d"(0u)
                      : "memory");
    return 1;
}

static void KERNEL_INIT ioapic_write(uint32_t reg, uint32_t val) {
    ioapic_base[0] = reg;
    ioapic_base[4] = val;
}

static uint32_t KERNEL_INIT ioapic_read(uint32_t reg) {
    ioapic_base[0] = reg;
    return ioapic_base[4];
}

#define SMP_TEMP_VIRT  TEMP_SLOT(4)
#define SMP_TEMP_VIRT2 TEMP_SLOT(5)

extern void temp_map_raw(uint64_t temp_virt, uint64_t phys_addr);
extern void temp_unmap_raw(uint64_t temp_virt);

void KERNEL_INIT acpi_read_phys(uint64_t phys_addr, void *buf, uint64_t len) {
    uint64_t page_base;
    uint64_t offset;
    uint64_t chunk;
    uint8_t *dst;
    uint8_t *src;
    uint64_t saved_flags;

    __asm__ volatile ("pushfq; pop %0; cli" : "=r"(saved_flags) :: "memory");

    dst = (uint8_t *)buf;
    while (len > 0) {
        page_base = phys_addr & ~0xFFFu;
        offset = phys_addr & 0xFFFu;
        chunk = 0x1000 - offset;
        if (chunk > len) chunk = len;

        temp_map_raw(SMP_TEMP_VIRT, page_base);
        src = (uint8_t *)(SMP_TEMP_VIRT + offset);
        memcpy(dst, src, chunk);
        temp_unmap_raw(SMP_TEMP_VIRT);

        dst += chunk;
        phys_addr += chunk;
        len -= chunk;
    }

    if (saved_flags & (1 << 9)) __asm__ volatile ("sti" ::: "memory");
}

static uint64_t KERNEL_INIT acpi_read32(uint64_t phys_addr) {
    uint64_t val;

    val = 0;
    acpi_read_phys(phys_addr, &val, 4);
    return val;
}

static uint64_t KERNEL_INIT acpi_read64(uint64_t phys_addr) {
    uint64_t val;

    val = 0;
    acpi_read_phys(phys_addr, &val, 8);
    return val;
}

static uint8_t *KERNEL_INIT find_rsdp(void) {
    uint8_t *p;
    uint8_t sum;
    int i;

    for (p = (uint8_t *)(0xE0000 + KERNEL_VMA); p < (uint8_t *)(0x100000 + KERNEL_VMA); p += 16) {
        if (memcmp(p, RSDP_SIG, 8) == 0) {
            sum = 0;
            for (i = 0; i < 20; i++) sum += p[i];
            if (sum == 0) return p;
        }
    }
    return NULL;
}

static void KERNEL_INIT parse_madt_phys(uint64_t madt_phys) {
    uint64_t length;
    uint64_t offset;
    uint64_t end_offset;
    uint8_t hdr[2];
    uint8_t entry_buf[12];
    uint8_t type;
    uint8_t entry_len;
    uint32_t lapic_flags;
    uint32_t ioapic_addr32;
    uint32_t gsi_base32;
    uint32_t gsi32;
    irq_override_t *new_overrides;

    length = acpi_read32(madt_phys + 4);
    lapic_phys = acpi_read32(madt_phys + 36);
    offset = 44;
    end_offset = length;

    while (offset + 2 <= end_offset) {
        acpi_read_phys(madt_phys + offset, hdr, 2);
        type = hdr[0];
        entry_len = hdr[1];

        if (entry_len < 2) break;
        if (offset + entry_len > end_offset) break;

        if (type == 0 && entry_len >= 8) {
            acpi_read_phys(madt_phys + offset, entry_buf, 8);
            lapic_flags = *(uint32_t *)(entry_buf + 4);
            if ((lapic_flags & 0x3) &&
                !smp_has_lapic_id(entry_buf[3]) &&
                smp_ensure_cpu_capacity(cpu_count + 1)) {
                cpus[cpu_count].lapic_id = entry_buf[3];
                cpus[cpu_count].processor_id = entry_buf[2];
                cpus[cpu_count].active = 0;
                cpus[cpu_count].bsp = 0;
                cpu_count++;
            }
        } else if (type == 1 && entry_len >= 12) {
            acpi_read_phys(madt_phys + offset, entry_buf, 12);
            ioapic_addr32 = *(uint32_t *)(entry_buf + 4);
            gsi_base32 = *(uint32_t *)(entry_buf + 8);
            ioapic_phys = (uint64_t)ioapic_addr32;
            ioapic_gsi_base = (uint64_t)gsi_base32;
        } else if (type == 2 && entry_len >= 10) {
            new_overrides = (irq_override_t *)krealloc(
                irq_overrides,
                (uint64_t)(irq_override_count + 1) *
                    sizeof(irq_override_t));
            if (new_overrides) {
                irq_overrides = new_overrides;
                acpi_read_phys(madt_phys + offset, entry_buf, 10);
                irq_overrides[irq_override_count].source = entry_buf[3];
                gsi32 = *(uint32_t *)(entry_buf + 4);
                irq_overrides[irq_override_count].gsi = (uint64_t)gsi32;
                irq_overrides[irq_override_count].flags =
                    *(uint16_t *)(entry_buf + 8);
                irq_override_count++;
            }
        }

        offset += entry_len;
    }
}

static void KERNEL_INIT ensure_timer_override(void) {
    irq_override_t *expanded;
    int i;

    for (i = 0; i < irq_override_count; i++) {
        if (irq_overrides && irq_overrides[i].source == 0) return;
    }
    if (irq_overrides) {
        expanded = (irq_override_t *)krealloc(
            irq_overrides,
            (uint64_t)(irq_override_count + 1) * sizeof(irq_override_t));
        if (!expanded) return;
        irq_overrides = expanded;
    } else {
        irq_overrides = (irq_override_t *)kmalloc(sizeof(irq_override_t));
        if (!irq_overrides) return;
    }
    irq_overrides[irq_override_count].source = 0;
    irq_overrides[irq_override_count].gsi = 2;
    irq_overrides[irq_override_count].flags = 0;
    irq_override_count++;
}

static uint8_t *KERNEL_INIT mb_rsdp_copy(void) {
    extern uint8_t early_acpi_rsdp[36];
    extern uint64_t early_acpi_rsdp_len;
    uint64_t len;
    uint64_t i;
    uint8_t sum;
    uint32_t total;

    len = early_acpi_rsdp_len > 36 ? 36 : early_acpi_rsdp_len;
    if (len < 20) return NULL;
    sum = 0;
    for (i = 0; i < 20; i++) sum += early_acpi_rsdp[i];
    if (sum) return NULL;
    if (len >= 36) {
        total = *(uint32_t *)(early_acpi_rsdp + 20);
        if (total != 36) return NULL;
        sum = 0;
        for (i = 0; i < 36; i++) sum += early_acpi_rsdp[i];
        if (sum) return NULL;
    }
    return early_acpi_rsdp;
}

static uint64_t acpi_sdt_phys KERNEL_INIT_BSS;
static uint64_t acpi_sdt_step KERNEL_INIT_BSS;

uint64_t KERNEL_INIT acpi_find_table(const char *sig, uint64_t index) {
    uint64_t len;
    uint64_t i;
    uint64_t phys;
    uint8_t s[4];

    if (!acpi_sdt_phys) return 0;
    len = acpi_read32(acpi_sdt_phys + 4);
    for (i = 36; i + acpi_sdt_step <= len; i += acpi_sdt_step) {
        phys = acpi_sdt_step == 4 ? acpi_read32(acpi_sdt_phys + i)
                                  : acpi_read64(acpi_sdt_phys + i);
        acpi_read_phys(phys, s, 4);
        if (memcmp(s, sig, 4) == 0 && index-- == 0) return phys;
    }
    return 0;
}

static int KERNEL_INIT find_madt_in(uint64_t sdt_phys, uint64_t step) {
    uint64_t sdt_len;
    int num_entries;
    int i;
    int found;
    uint64_t table_phys;
    uint8_t sig[4];

    sdt_len = acpi_read32(sdt_phys + 4);
    if (sdt_len < 36 || sdt_len > 0x100000) return 0;
    acpi_sdt_phys = sdt_phys;
    acpi_sdt_step = step;
    num_entries = (int)((sdt_len - 36) / step);
    found = 0;
    for (i = 0; i < num_entries; i++) {
        if (step == 4)
            table_phys = acpi_read32(sdt_phys + 36 + (uint64_t)i * 4);
        else
            table_phys = acpi_read64(sdt_phys + 36 + (uint64_t)i * 8);
        acpi_read_phys(table_phys, sig, 4);
        if (!found && memcmp(sig, "APIC", 4) == 0) {
            parse_madt_phys(table_phys);
            found = 1;
        } else if (memcmp(sig, "FACP", 4) == 0) {
            power_acpi_init(table_phys);
        } else if (memcmp(sig, "HPET", 4) == 0) {
            hpet_init(table_phys);
        }
    }
    return found;
}

static void KERNEL_INIT find_acpi_tables(void) {
    extern uint64_t early_acpi_rsdp_len;
    uint8_t *copy;
    uint8_t *rsdp;
    uint64_t rsdt_phys;
    uint64_t xsdt_phys;

    acpi_sdt_phys = 0;
    copy = mb_rsdp_copy();
    rsdp = copy ? copy : find_rsdp();
    if (!rsdp) {
        KERNEL_INIT_LOG("SMP: RSDP not found, assuming single CPU\n");
        ensure_timer_override();
        cpus[0].lapic_id = 0;
        cpus[0].processor_id = 0;
        cpus[0].bsp = 1;
        cpus[0].active = 1;
        cpu_count = 1;
        return;
    }
    if (copy)
        KERNEL_INIT_LOG("SMP: RSDP from multiboot\n");

    rsdt_phys = (uint64_t)(*(uint32_t *)(rsdp + 16));
    if (find_madt_in(rsdt_phys, 4)) {
        ensure_timer_override();
        return;
    }
    if (copy && early_acpi_rsdp_len >= 36) {
        xsdt_phys = *(uint64_t *)(copy + 24);
        if (find_madt_in(xsdt_phys, 8)) {
            ensure_timer_override();
            return;
        }
    }

    KERNEL_INIT_LOG("SMP: MADT not found\n");
    ensure_timer_override();
    cpus[0].lapic_id = 0;
    cpus[0].processor_id = 0;
    cpus[0].bsp = 1;
    cpus[0].active = 1;
    cpu_count = 1;
}

void KERNEL_INIT lapic_init(void) {
    uint64_t svr;

    vmm_map_page(LAPIC_VIRT_BASE, lapic_phys, 0x013);
    lapic_base = (volatile uint32_t *)LAPIC_VIRT_BASE;

    svr = lapic_read(LAPIC_REG_SVR);
    svr |= LAPIC_SVR_ENABLE;
    svr = (svr & ~0xFF) | 0xFF;
    lapic_write(LAPIC_REG_SVR, svr);

    lapic_write(LAPIC_REG_TIMER, LAPIC_TIMER_MASKED);
    lapic_write(0x350, 0x10000);
    lapic_write(0x360, 0x10000);
    lapic_write(0x370, 0x10000);

    lapic_write(LAPIC_REG_TPR, 0);
    lapic_write(LAPIC_REG_ESR, 0);
    lapic_write(LAPIC_REG_ESR, 0);
    lapic_write(LAPIC_REG_EOI, 0);
}

static void KERNEL_INIT smp_idle_init(void) {
    uint32_t eax;
    uint32_t ebx;
    uint32_t ecx;
    uint32_t edx;
    uint32_t states;
    int arat;
    int c;

    eax = 0;
    ecx = 0;
    __asm__ volatile ("cpuid" : "+a"(eax), "=b"(ebx), "+c"(ecx), "=d"(edx));
    if (eax < 6) return;
    eax = 1;
    ecx = 0;
    __asm__ volatile ("cpuid" : "+a"(eax), "=b"(ebx), "+c"(ecx), "=d"(edx));
    if (!(ecx & (1u << 3))) return;
    eax = 6;
    ecx = 0;
    __asm__ volatile ("cpuid" : "+a"(eax), "=b"(ebx), "+c"(ecx), "=d"(edx));
    arat = (eax & (1u << 2)) != 0;
    eax = 5;
    ecx = 0;
    __asm__ volatile ("cpuid" : "+a"(eax), "=b"(ebx), "+c"(ecx), "=d"(edx));
    states = (ecx & 1u) ? edx : 0;
    mwait_hint = 0;
    for (c = arat ? 7 : 1; c >= 1; c--) {
        if ((states >> (c * 4)) & 0xF) {
            mwait_hint = ((c - 1) << 4) | (((states >> (c * 4)) & 0xF) - 1);
            break;
        }
    }
}

void smp_cpu_idle(void) {
    cpu_info_t *cpu;

    __asm__ volatile ("cli" ::: "memory");
    if (mwait_hint < 0) {
        __asm__ volatile ("sti; hlt" ::: "memory");
        return;
    }
    cpu = smp_this_cpu();
    __asm__ volatile ("monitor" :: "a"(&cpu->wake_pending), "c"(0), "d"(0));
    if (__atomic_load_n(&cpu->wake_pending, __ATOMIC_ACQUIRE)) {
        __asm__ volatile ("sti" ::: "memory");
        return;
    }
    __asm__ volatile ("sti; mwait" :: "a"(mwait_hint), "c"(0) : "memory");
}

void smp_tick_stop(void) {
    lapic_write(LAPIC_REG_TIMER_ICR, 0);
}

static int smp_aps_idle(void) {
    int i;

    for (i = 0; i < cpu_count; i++) {
        if (cpus[i].active && !cpus[i].bsp &&
            !__atomic_load_n(&cpus[i].tick_stopped, __ATOMIC_SEQ_CST))
            return 0;
    }
    return 1;
}

void smp_tick_rearm(void) {
    uint64_t deadline;
    uint64_t now;
    uint64_t count;

    if (!lapic_oneshot) return;
    deadline = task_next_wake_ns();
    if (bsp_tick_ns < deadline) deadline = bsp_tick_ns;
    now = timekeeping_monotonic_ns();
    count = deadline > now ? (uint64_t)((__uint128_t)(deadline - now) *
                                        lapic_timer_reload / lapic_tick_ns) : 1;
    if (!count) count = 1;
    if (count > 0xFFFFFFFFu) count = 0xFFFFFFFFu;
    __atomic_store_n(&bsp_armed_ns, deadline, __ATOMIC_RELEASE);
    lapic_write(LAPIC_REG_TIMER_ICR, (uint32_t)count);
}

int smp_tick_due(void) {
    uint64_t now;

    if (!lapic_oneshot) return 1;
    now = timekeeping_monotonic_ns();
    if (now + lapic_tick_ns / 8 < bsp_tick_ns) return 0;
    __atomic_store_n(&bsp_stretched, 0, __ATOMIC_SEQ_CST);
    bsp_tick_ns += lapic_tick_ns;
    if (bsp_tick_ns <= now) bsp_tick_ns = now + lapic_tick_ns;
    return 1;
}

void smp_tick_resume(void) {
    if (!__atomic_load_n(&bsp_stretched, __ATOMIC_SEQ_CST)) return;
    __atomic_store_n(&bsp_stretched, 0, __ATOMIC_SEQ_CST);
    pit_advance_ticks();
    bsp_tick_ns = timekeeping_monotonic_ns() + lapic_tick_ns;
    smp_tick_rearm();
}

void smp_tick_idle(void) {
    uint64_t next;

    if (!lapic_oneshot) return;
    if (!smp_aps_idle() ||
        task_cpu_has_work((int)(smp_this_cpu() - cpus))) {
        smp_tick_resume();
        return;
    }
    next = pit_idle_deadline_ns();
    if (next <= bsp_tick_ns) {
        smp_tick_resume();
        return;
    }
    __atomic_store_n(&bsp_stretched, 1, __ATOMIC_SEQ_CST);
    if (!smp_aps_idle()) {
        smp_tick_resume();
        return;
    }
    bsp_tick_ns = next;
    smp_tick_rearm();
}

void smp_tick_deadline(uint64_t deadline) {
    cpu_info_t *cpu;
    uint64_t flags;

    if (!lapic_oneshot ||
        deadline >= __atomic_load_n(&bsp_armed_ns, __ATOMIC_ACQUIRE))
        return;
    cpu = smp_this_cpu();
    if (cpu && !cpu->bsp) {
        lapic_send_ipi(bsp_lapic_id, IPI_WAKE_VECTOR);
        return;
    }
    __asm__ volatile ("pushfq; popq %0; cli" : "=r"(flags) :: "memory");
    smp_tick_rearm();
    if (flags & (1u << 9)) __asm__ volatile ("sti" ::: "memory");
}

uint64_t smp_tick_restart(cpu_info_t *cpu) {
    if (cpu && cpu->bsp) {
        if (__atomic_load_n(&bsp_stretched, __ATOMIC_SEQ_CST) &&
            !smp_aps_idle())
            smp_tick_resume();
        else if (lapic_oneshot && task_next_wake_ns() <
                 __atomic_load_n(&bsp_armed_ns, __ATOMIC_ACQUIRE))
            smp_tick_rearm();
        return 0;
    }
    if (!cpu || !__atomic_load_n(&cpu->tick_stopped, __ATOMIC_ACQUIRE))
        return 0;
    __atomic_store_n(&cpu->tick_stopped, 0, __ATOMIC_SEQ_CST);
    lapic_write(LAPIC_REG_TIMER_ICR, lapic_timer_reload);
    if (lapic_oneshot) {
        pit_advance_ticks();
        if (__atomic_load_n(&bsp_stretched, __ATOMIC_SEQ_CST))
            lapic_send_ipi(bsp_lapic_id, IPI_WAKE_VECTOR);
    }
    return tick_count - cpu->tick_stop_tick;
}

void lapic_eoi(void) {
    if (lapic_base) {
        lapic_write(LAPIC_REG_EOI, 0);
    }
}

uint64_t lapic_get_id(void) {
    if (!lapic_base) return 0;
    return lapic_read(LAPIC_REG_ID) >> 24;
}

void lapic_send_ipi(uint64_t apic_id, uint64_t vector) {
    uint64_t wait;
    uint64_t flags;

    __asm__ volatile ("pushfq; popq %0; cli" : "=r"(flags) :: "memory");
    wait = SMP_IPI_WAIT_SPINS;
    while ((lapic_read(LAPIC_REG_ICR_LO) & ICR_DELIVERY_STATUS) && wait > 0) {
        smp_tlb_flush_poll();
        __asm__ volatile ("pause" ::: "memory");
        wait--;
    }
    if (lapic_read(LAPIC_REG_ICR_LO) & ICR_DELIVERY_STATUS) {
        if (flags & (1ULL << 9)) __asm__ volatile ("sti" ::: "memory");
        return;
    }
    lapic_write(LAPIC_REG_ICR_HI, apic_id << 24);
    lapic_write(LAPIC_REG_ICR_LO, vector);
    wait = SMP_IPI_WAIT_SPINS;
    while ((lapic_read(LAPIC_REG_ICR_LO) & ICR_DELIVERY_STATUS) && wait > 0) {
        smp_tlb_flush_poll();
        __asm__ volatile ("pause" ::: "memory");
        wait--;
    }
    if (flags & (1ULL << 9)) __asm__ volatile ("sti" ::: "memory");
}

void KERNEL_INIT ioapic_init(void) {
    uint64_t ver;

    vmm_map_page(IOAPIC_VIRT_BASE, ioapic_phys, 0x013);
    ioapic_base = (volatile uint32_t *)IOAPIC_VIRT_BASE;

    ver = ioapic_read(IOAPIC_REG_VER);
    ioapic_max_redir = (ver >> 16) & 0xFF;

    KERNEL_INIT_LOG("SMP: IOAPIC at phys 0x%016lX, max redirection entries: %u\n",
           ioapic_phys, ioapic_max_redir);
}

static uint64_t KERNEL_INIT irq_to_gsi(uint8_t irq) {
    int i;

    if (!irq_overrides) return (uint64_t)irq;
    for (i = 0; i < irq_override_count; i++) {
        if (irq_overrides[i].source == irq) {
            return irq_overrides[i].gsi;
        }
    }
    return (uint64_t)irq;
}

void KERNEL_INIT ioapic_route_irq(uint8_t irq, uint8_t vector,
                                  uint64_t dest_apic_id) {
    uint64_t redtbl_lo;
    uint64_t redtbl_hi;
    uint64_t reg;
    uint64_t gsi;

    gsi = irq_to_gsi(irq);
    if (gsi > ioapic_max_redir) return;

    reg = IOAPIC_REG_REDTBL + gsi * 2;
    redtbl_lo = vector;
    redtbl_hi = dest_apic_id << 24;
    ioapic_write(reg + 1, redtbl_hi);
    ioapic_write(reg, redtbl_lo);
}


void KERNEL_INIT ioapic_mask_irq(uint8_t irq) {    uint64_t reg;
    uint64_t lo;
    uint64_t gsi;

    gsi = irq_to_gsi(irq);
    if (gsi > ioapic_max_redir) return;

    reg = IOAPIC_REG_REDTBL + gsi * 2;
    lo = ioapic_read(reg);
    lo |= (1 << 16);
    ioapic_write(reg, lo);
}

static void KERNEL_INIT pic_disable(void) {
    outb(0xA1, 0xFF);
    outb(0x21, 0xFF);
}

static void KERNEL_INIT delay_ms(uint64_t ms) {
    uint64_t i;
    uint64_t j;
    for (i = 0; i < ms; i++) {
        for (j = 0; j < 10000; j++) {
            __asm__ volatile ("pause");
        }
    }
}

int smp_processor_id(void) {
    cpu_info_t *cpu;
    uintptr_t address;
    uintptr_t base;
    uintptr_t end;
    uint64_t id;
    int i;

    if (smp_gs_ready && cpus && cpu_count > 0) {
        __asm__ volatile ("movq %%gs:0, %0" : "=r"(cpu));
        address = (uintptr_t)cpu;
        base = (uintptr_t)cpus;
        end = base + (uintptr_t)cpu_count * sizeof(cpu_info_t);
        if (address >= base && address < end &&
            (address - base) % sizeof(cpu_info_t) == 0 &&
            cpu->self == cpu)
            return (int)((address - base) / sizeof(cpu_info_t));
    }
    if (!lapic_base) return 0;
    id = lapic_get_id();
    for (i = 0; i < cpu_count; i++) {
        if (cpus[i].lapic_id == id) return i;
    }
    return 0;
}

cpu_info_t *smp_this_cpu(void) {
    cpu_info_t *cpu;
    uintptr_t address;
    uintptr_t base;
    uintptr_t end;
    int idx;

    if (smp_gs_ready && cpus && cpu_count > 0) {
        __asm__ volatile ("movq %%gs:0, %0" : "=r"(cpu));
        address = (uintptr_t)cpu;
        base = (uintptr_t)cpus;
        end = base + (uintptr_t)cpu_count * sizeof(cpu_info_t);
        if (address >= base && address < end &&
            (address - base) % sizeof(cpu_info_t) == 0 &&
            cpu->self == cpu) {
            return cpu;
        }
    }
    idx = smp_processor_id();
    if (idx < 0 || idx >= cpu_count) idx = 0;
    cpu = &cpus[idx];
    cpu->self = cpu;
    if (smp_gs_ready) smp_set_cpu_base(cpu);
    return cpu;
}

task_t *smp_current_task_safe(void) {
    cpu_info_t *cpu;
    uint64_t id;
    int i;

    if (!cpus || cpu_count <= 0)
        return NULL;
    if (smp_gs_ready) {
        cpu = smp_this_cpu();
        return cpu ? cpu->running_task : NULL;
    }
    if (!lapic_base)
        return cpus[0].running_task;
    id = lapic_get_id();
    for (i = 0; i < cpu_count; i++) {
        if (cpus[i].lapic_id == id)
            return cpus[i].running_task;
    }
    return NULL;
}

static void smp_set_cpu_base(cpu_info_t *cpu) {
    uint64_t base;

    base = (uint64_t)(uintptr_t)cpu;
    __asm__ volatile (
        "wrmsr"
        :
        : "c"(0xC0000101u),
          "a"((uint32_t)(base & 0xFFFFFFFFu)),
          "d"((uint32_t)(base >> 32))
        : "memory"
    );
}

int smp_is_bsp(void) {
    cpu_info_t *cpu;

    cpu = smp_this_cpu();
    return cpu ? cpu->bsp : 1;
}

void smp_tlb_flush_all(void) {
    uint64_t my_id;
    int i;

    if (!lapic_base || cpu_count <= 1) return;

    my_id = lapic_get_id();
    for (i = 0; i < cpu_count; i++) {
        if (cpus[i].lapic_id == my_id) continue;
        if (!cpus[i].active) continue;
        lapic_send_ipi(cpus[i].lapic_id, IPI_TLB_FLUSH_VECTOR);
    }
}

void smp_tlb_flush_ack(void) {
    cpu_info_t *cpu;
    uint64_t generation;
    uint64_t cr3;
    uint64_t flags;

    __asm__ volatile ("pushfq; popq %0; cli" : "=r"(flags) :: "memory");
    cpu = smp_this_cpu();
    generation = __atomic_load_n(&cpu->tlb_request, __ATOMIC_ACQUIRE);
    __asm__ volatile ("mov %%cr3, %0; mov %0, %%cr3"
                      : "=r"(cr3) :: "memory");
    __atomic_store_n(&cpu->tlb_ack, generation, __ATOMIC_RELEASE);
    if (flags & (1ULL << 9)) __asm__ volatile ("sti" ::: "memory");
}

void smp_tlb_flush_poll(void) {
    cpu_info_t *cpu;
    uint64_t flags;

    if (!__atomic_load_n(&smp_percpu_irq_ready, __ATOMIC_ACQUIRE)) return;
    cpu = smp_this_cpu();
    if (__atomic_load_n(&cpu->tlb_request, __ATOMIC_ACQUIRE) <=
        __atomic_load_n(&cpu->tlb_ack, __ATOMIC_RELAXED)) return;
    __asm__ volatile ("pushfq; popq %0; cli" : "=r"(flags) :: "memory");
    cpu = smp_this_cpu();
    if (__atomic_load_n(&cpu->tlb_request, __ATOMIC_ACQUIRE) >
        __atomic_load_n(&cpu->tlb_ack, __ATOMIC_RELAXED))
        smp_tlb_flush_ack();
    if (flags & (1ULL << 9)) __asm__ volatile ("sti" ::: "memory");
}

extern int task_pml4_live_on(int cpu, uint64_t pml4_phys);

static int smp_tlb_target(int i, int initiator, uint64_t pml4) {
    return i != initiator && cpus[i].active &&
           (!pml4 || task_pml4_live_on(i, pml4));
}

static int smp_tlb_flush_complete(int initiator, uint64_t generation,
                                  uint64_t pml4) {
    int i;

    for (i = 0; i < cpu_count; i++) {
        if (!smp_tlb_target(i, initiator, pml4)) continue;
        if (__atomic_load_n(&cpus[i].tlb_ack, __ATOMIC_ACQUIRE) < generation)
            return 0;
    }
    return 1;
}

static void smp_tlb_flush_send_missing(int initiator, uint64_t generation,
                                       uint64_t pml4) {
    int i;

    for (i = 0; i < cpu_count; i++) {
        if (!smp_tlb_target(i, initiator, pml4)) continue;
        if (__atomic_load_n(&cpus[i].tlb_ack, __ATOMIC_ACQUIRE) >= generation)
            continue;
        lapic_send_ipi(cpus[i].lapic_id, IPI_TLB_FLUSH_VECTOR);
    }
}

int smp_tlb_flush_all_sync(void) {
    return smp_tlb_flush_sync(0);
}

int smp_tlb_flush_sync(uint64_t pml4) {
    uint64_t wait;
    uint64_t flags;
    uint64_t generation;
    uint64_t requested;
    int initiator;
    int i;

    if (!lapic_base || cpu_count <= 1) return 0;
    __asm__ volatile ("pushfq; popq %0; cli" : "=r"(flags) :: "memory");
    initiator = smp_processor_id();
    generation = __atomic_add_fetch(&smp_tlb_flush_generation, 1,
                                     __ATOMIC_SEQ_CST);
    for (i = 0; i < cpu_count; i++) {
        if (i != initiator && !smp_tlb_target(i, initiator, pml4)) continue;
        requested = __atomic_load_n(&cpus[i].tlb_request, __ATOMIC_ACQUIRE);
        while (requested < generation &&
               !__atomic_compare_exchange_n(&cpus[i].tlb_request,
                   &requested, generation, 0, __ATOMIC_SEQ_CST,
                   __ATOMIC_ACQUIRE))
            smp_tlb_flush_poll();
    }
    smp_tlb_flush_poll();
    smp_tlb_flush_send_missing(initiator, generation, pml4);
    for (;;) {
        for (wait = SMP_IPI_WAIT_SPINS; wait > 0; wait--) {
            smp_tlb_flush_poll();
            if (smp_tlb_flush_complete(initiator, generation, pml4)) break;
            __asm__ volatile ("pause" ::: "memory");
        }
        if (wait) break;
        smp_tlb_flush_send_missing(initiator, generation, pml4);
    }
    smp_tlb_flush_poll();
    if (flags & (1ULL << 9)) __asm__ volatile ("sti" ::: "memory");
    return 0;
}

void smp_stop_other_cpus(void) {
    uint64_t my_id;
    int i;

    if (!lapic_base || cpu_count <= 1) return;
    my_id = lapic_get_id();
    for (i = 0; i < cpu_count; i++) {
        if (!cpus[i].active || cpus[i].lapic_id == my_id) continue;
        lapic_send_ipi(cpus[i].lapic_id, 255);
    }
}

static void smp_read_cpu_id(cpu_info_t *cpu) {
    uint32_t eax, ebx, ecx, edx;

    __asm__ volatile("cpuid" : "=a"(eax), "=b"(ebx), "=c"(ecx),
                     "=d"(edx) : "a"(0));
    memcpy(cpu->vendor, &ebx, 4);
    memcpy(cpu->vendor + 4, &edx, 4);
    memcpy(cpu->vendor + 8, &ecx, 4);
    cpu->vendor[12] = '\0';
    if (eax >= 1) {
        __asm__ volatile("cpuid" : "=a"(eax), "=b"(ebx), "=c"(ecx),
                         "=d"(edx) : "a"(1));
        cpu->cpu_signature = eax;
    }
}

void ap_main(void);
extern int pt_temp_prepare_cpu(int cpu);

void ap_main(void) {
    uint64_t id;
    int cpu_idx;
    int i;

    id = lapic_get_id();

    cpu_idx = -1;
    for (i = 0; i < cpu_count; i++) {
        if (cpus[i].lapic_id == id) {
            cpu_idx = i;
            break;
        }
    }

    if (cpu_idx >= 0 && cpus[cpu_idx].gdt && cpus[cpu_idx].tss) {
        gdt_init_ap(cpus[cpu_idx].gdt, cpus[cpu_idx].tss,
                    cpus[cpu_idx].kernel_stack, cpus[cpu_idx].fault_stack,
                    cpus[cpu_idx].nmi_stack);
    }
    x86_security_enable();
    fpu_cpu_init();
    smp_init_idle_poll_control();

    if (cpu_idx >= 0)
        smp_set_cpu_base(&cpus[cpu_idx]);

    idt_load();
    lapic_write(LAPIC_REG_SVR,
                ((lapic_read(LAPIC_REG_SVR) | LAPIC_SVR_ENABLE) & ~0xFFu) | 0xFFu);
    lapic_write(LAPIC_REG_TIMER, LAPIC_TIMER_MASKED);
    lapic_write(0x350, 0x10000);
    lapic_write(0x360, 0x10000);
    lapic_write(0x370, 0x10000);
    lapic_write(LAPIC_REG_ESR, 0);
    lapic_write(LAPIC_REG_ESR, 0);
    lapic_write(LAPIC_REG_EOI, 0);
    lapic_write(LAPIC_REG_TPR, 0xFF);

    if (cpu_idx >= 0) {
        smp_read_cpu_id(&cpus[cpu_idx]);
        cpus[cpu_idx].active = 1;
        cpus[cpu_idx].scheduler_lock_depth = 0;
        cpus[cpu_idx].sched_saved_rflags = 0;
        cpus[cpu_idx].schedule_force = 0;
    }

    __sync_fetch_and_add(&cpus_booted, 1);

    while (!__atomic_load_n(&smp_percpu_irq_ready, __ATOMIC_ACQUIRE))
        __asm__ volatile ("pause" ::: "memory");

    lapic_write(LAPIC_REG_TPR, 0);
    __asm__ volatile ("sti" ::: "memory");

    while (!smp_scheduler_ready)
        __asm__ volatile ("pause" ::: "memory");

    __asm__ volatile ("cli" ::: "memory");
    lapic_write(LAPIC_REG_TIMER_DCR, 0x03);
    lapic_write(LAPIC_REG_TIMER, LAPIC_TIMER_PERIODIC | 32);
    lapic_write(LAPIC_REG_TIMER_ICR, lapic_timer_reload);
    lapic_write(LAPIC_REG_TPR, 0);
    __asm__ volatile ("sti" ::: "memory");

    for (;;) smp_cpu_idle();
}

void KERNEL_INIT smp_start_aps(void) {
    uint64_t tramp_size;
    uint64_t bsp_id;
    int i;
    volatile int timeout;
    volatile uint64_t *tramp_cr3;
    volatile uint64_t *tramp_stack;
    volatile uint32_t *tramp_flag;
    volatile uint64_t *tramp_entry;
    int aps_prepared;

    tramp_size = (uint64_t)(ap_tramp_end - ap_tramp_start);
    if (tramp_size > 0x1000) {
        KERNEL_INIT_LOG("SMP: trampoline too large (%u bytes)\n", tramp_size);
        return;
    }

    vmm_map_page(AP_TRAMPOLINE_PHYS, AP_TRAMPOLINE_PHYS, 0x003);
    memcpy((void *)AP_TRAMPOLINE_PHYS, ap_tramp_start, tramp_size);

    tramp_cr3   = (volatile uint64_t *)(AP_TRAMPOLINE_PHYS +
                  ((uint8_t *)&ap_boot_cr3 - ap_tramp_start));
    tramp_stack = (volatile uint64_t *)(AP_TRAMPOLINE_PHYS +
                  ((uint8_t *)&ap_boot_stack - ap_tramp_start));
    tramp_flag  = (volatile uint32_t *)(AP_TRAMPOLINE_PHYS +
                  ((uint8_t *)&ap_boot_flag - ap_tramp_start));
    tramp_entry = (volatile uint64_t *)(AP_TRAMPOLINE_PHYS +
                  ((uint8_t *)&ap_boot_entry - ap_tramp_start));

    *tramp_entry = (uint64_t)(uintptr_t)ap_main;

    bsp_id = lapic_get_id();
    aps_prepared = 0;

    for (i = 0; i < cpu_count; i++) {
        if (cpus[i].lapic_id == bsp_id) {
            cpus[i].bsp = 1;
            cpus[i].active = 1;
            continue;
        }

        if (pt_temp_prepare_cpu(i) != 0) {
            KERNEL_INIT_LOG("SMP: no temp mapping slots for CPU %u\n", cpus[i].lapic_id);
            continue;
        }
        cpus[i].kernel_stack = kstack_alloc();
        if (!cpus[i].kernel_stack) {
            KERNEL_INIT_LOG("SMP: failed to allocate stack for CPU %u\n", cpus[i].lapic_id);
            continue;
        }
        cpus[i].fault_stack = kstack_alloc();
        if (cpus[i].fault_stack) cpus[i].nmi_stack = kstack_alloc();
        if (!cpus[i].nmi_stack) {
            kstack_free(cpus[i].fault_stack);
            cpus[i].fault_stack = NULL;
            kstack_free(cpus[i].kernel_stack);
            cpus[i].kernel_stack = NULL;
            KERNEL_INIT_LOG("SMP: failed to allocate exception stacks for CPU %u\n",
                            cpus[i].lapic_id);
            continue;
        }

        cpus[i].gdt = (uint8_t *)cpus[i].kernel_stack + KSTACK_GDT_OFFSET;
        cpus[i].tss = (uint8_t *)cpus[i].kernel_stack + KSTACK_TSS_OFFSET;
        task_prepare_cpu_idle(&cpus[i]);
        aps_prepared++;
    }

    for (i = 0; i < cpu_count; i++) {
        if (cpus[i].lapic_id == bsp_id || !cpus[i].kernel_stack) continue;
        lapic_send_ipi(cpus[i].lapic_id, ICR_INIT | ICR_LEVEL_ASSERT);
    }
    if (aps_prepared > 0) delay_ms(10);
    for (i = 0; i < cpu_count; i++) {
        if (cpus[i].lapic_id == bsp_id || !cpus[i].kernel_stack) continue;
        lapic_send_ipi(cpus[i].lapic_id, ICR_INIT | ICR_LEVEL_DEASSERT);
    }

    for (i = 0; i < cpu_count; i++) {
        if (cpus[i].lapic_id == bsp_id || !cpus[i].kernel_stack) continue;
        *tramp_stack = (uint64_t)cpus[i].kernel_stack + KSTACK_RUNTIME_SIZE;
        *tramp_cr3 = read_cr3();
        *tramp_flag = 0;
        __sync_synchronize();

        lapic_send_ipi(cpus[i].lapic_id,
                       ICR_STARTUP | (AP_TRAMPOLINE_PHYS >> 12));
        timeout = 100000;
        while (!*tramp_flag && --timeout > 0) {
            __asm__ volatile ("pause");
        }

        if (!*tramp_flag) {
            lapic_send_ipi(cpus[i].lapic_id,
                           ICR_STARTUP | (AP_TRAMPOLINE_PHYS >> 12));
            delay_ms(1);
            timeout = 100000;
            while (!*tramp_flag && --timeout > 0) {
                __asm__ volatile ("pause");
            }
        }

        if (*tramp_flag) {
            KERNEL_INIT_LOG("SMP: CPU %u (LAPIC ID %u) started\n",
                   i, cpus[i].lapic_id);
        } else {
            KERNEL_INIT_LOG("SMP: CPU %u (LAPIC ID %u) failed to start\n",
                   i, cpus[i].lapic_id);
        }
    }
}

void KERNEL_INIT lapic_timer_init(uint64_t freq_hz) {
    uint64_t initial;
    uint64_t reload;
    uint64_t start_ticks;
    uint64_t elapsed_ticks;
    uint64_t timer_frequency;
    uint64_t start_ns;
    uint64_t elapsed_ns;
    uint64_t flags;
    uint64_t spins;

    if (freq_hz == 0) freq_hz = 1000;
    lapic_write(LAPIC_REG_TIMER_DCR, 0x03);

    lapic_write(LAPIC_REG_TIMER, LAPIC_TIMER_MASKED | 32);
    lapic_write(LAPIC_REG_TIMER_ICR, 0xFFFFFFFF);
    start_ns = tsc_available() ? tsc_get_ns() : 0;

    __asm__ volatile ("pushfq; popq %0" : "=r"(flags) :: "memory");
    __asm__ volatile ("sti" ::: "memory");
    start_ticks = pit_get_ticks();
    elapsed_ticks = 10;
    spins = 0;
    if (start_ns) {
        while (tsc_get_ns() - start_ns < 2000000ULL)
            __asm__ volatile ("pause");
    } else do {
        __asm__ volatile ("hlt" ::: "memory");
        elapsed_ticks = pit_get_ticks() - start_ticks;
        if (++spins > 1000000000ULL)
            kernel_panic(KERNEL_INIT_STRING("LAPIC calibration: PIT ticks not advancing"), NULL);
    } while (elapsed_ticks < 10);
    __asm__ volatile ("cli" ::: "memory");

    initial = 0xFFFFFFFF - lapic_read(LAPIC_REG_TIMER_CCR);
    elapsed_ns = tsc_available() ? tsc_get_ns() - start_ns : 0;
    timer_frequency = pit_get_frequency();
    if (timer_frequency == 0) timer_frequency = pit_freq;
    if (timer_frequency == 0) timer_frequency = 1000;

    if (elapsed_ns) {
        reload = (uint64_t)(((__uint128_t)initial * 1000000000ULL) /
                            ((__uint128_t)elapsed_ns * freq_hz));
    } else {
        reload = initial * timer_frequency;
        reload /= elapsed_ticks * freq_hz;
    }
    if (reload == 0) reload = 1;
    if (reload > 0xFFFFFFFFu) reload = 0xFFFFFFFFu;

    lapic_timer_reload = (uint32_t)reload;
    if (tsc_available()) {
        lapic_tick_ns = 1000000000ULL / freq_hz;
        bsp_lapic_id = lapic_get_id();
        lapic_write(LAPIC_REG_TIMER, 32);
        bsp_tick_ns = timekeeping_monotonic_ns() + lapic_tick_ns;
        lapic_oneshot = 1;
        smp_tick_rearm();
    } else {
        lapic_write(LAPIC_REG_TIMER, LAPIC_TIMER_PERIODIC | 32);
        lapic_write(LAPIC_REG_TIMER_ICR, lapic_timer_reload);
    }

    if (flags & (1u << 9))
        __asm__ volatile ("sti" ::: "memory");
}

void KERNEL_INIT smp_enable_scheduling(void) {
    __sync_synchronize();
    smp_scheduler_ready = 1;
}

int smp_scheduling_enabled(void) {
    return smp_scheduler_ready != 0;
}

void KERNEL_INIT smp_init(void) {
    uint64_t bsp_apic_id;
    int i;
    int found;

    find_acpi_tables();

    if (cpu_count == 0) {
        cpus[0].lapic_id = 0;
        cpus[0].processor_id = 0;
        cpus[0].bsp = 1;
        cpus[0].active = 1;
        cpu_count = 1;
    }

    KERNEL_INIT_LOG("SMP: Found %d CPU(s)\n", cpu_count);

    if (smp_init_idle_poll_control())
        KERNEL_INIT_LOG("SMP: KVM idle halt polling disabled for this guest\n");

    lapic_init();
    smp_idle_init();

    bsp_apic_id = lapic_get_id();
    found = 0;
    for (i = 0; i < cpu_count; i++) {
        if (cpus[i].lapic_id == bsp_apic_id) {
            cpus[i].bsp = 1;
            cpus[i].active = 1;
            found = 1;
        }
    }

    if (!found && smp_ensure_cpu_capacity(cpu_count + 1)) {
        cpus[cpu_count].lapic_id = bsp_apic_id;
        cpus[cpu_count].processor_id = 0;
        cpus[cpu_count].bsp = 1;
        cpus[cpu_count].active = 1;
        cpu_count++;
    }

    for (i = 0; i < cpu_count; i++)
        cpus[i].self = &cpus[i];
    smp_set_cpu_base(smp_this_cpu());
    smp_read_cpu_id(smp_this_cpu());
    smp_gs_ready = 1;

    ioapic_init();
    pic_disable();

    ioapic_route_irq(0, 32, bsp_apic_id);
    ioapic_route_irq(1, 33, bsp_apic_id);
    {
        uint64_t gsi0;
        uint64_t gsi1;
        uint64_t gsi_i;
        gsi0 = irq_to_gsi(0);
        gsi1 = irq_to_gsi(1);
        for (i = 2; i < 16; i++) {
            gsi_i = irq_to_gsi((uint8_t)i);
            if (gsi_i == gsi0 || gsi_i == gsi1)
                continue;
            ioapic_route_irq(i, 32 + i, bsp_apic_id);
        }
    }
    if (cpu_count > 1) {
        smp_start_aps();

        {
            int expected_aps;
            volatile int ap_timeout;

            expected_aps = cpu_count - 1;
            ap_timeout = 1000000;
            while (cpus_booted < expected_aps && --ap_timeout > 0)
                __asm__ volatile ("pause");
            if (cpus_booted < expected_aps) {
                KERNEL_INIT_LOG("SMP: Warning: only %d of %d APs finished init\n",
                       cpus_booted, expected_aps);
            }
        }
    }
    __atomic_store_n(&smp_percpu_irq_ready, 1, __ATOMIC_RELEASE);
    KERNEL_INIT_LOG("SMP: %d CPU(s) active\n", cpus_booted + 1);
}
