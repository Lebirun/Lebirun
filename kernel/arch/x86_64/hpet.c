#include <lebirun/hpet.h>
#include <lebirun/common.h>
#include <lebirun/mem_map.h>
#include <lebirun/timekeeping.h>
#include <lebirun/spinlock.h>
#include <lebirun/io.h>
#include <stdint.h>

#define HPET_VIRT_BASE (KERNEL_VMA + 0x37000000ULL)
#define HPET_CAP     (0x000 / 8)
#define HPET_CONF    (0x010 / 8)
#define HPET_COUNTER (0x0F0 / 8)

extern void acpi_read_phys(uint64_t phys_addr, void *buf, uint64_t len);

static volatile uint64_t *hpet_base;
static uint64_t hpet_period_fs;
static uint64_t hpet_last;
static uint64_t hpet_reference;
static spinlock_t hpet_lock;
static int hpet_wide;

void KERNEL_INIT hpet_init(uint64_t table_phys) {
    uint8_t gas[12];
    uint64_t phys;
    uint64_t cap;
    uint64_t conf;
    uint32_t spins;

    if (hpet_base) return;
    acpi_read_phys(table_phys + 40, gas, sizeof(gas));
    phys = *(uint64_t *)(gas + 4);
    if (gas[0] != 0 || !phys) return;

    vmm_map_page(HPET_VIRT_BASE, phys & ~(PAGE_SIZE - 1), 0x013);
    hpet_base = (volatile uint64_t *)(HPET_VIRT_BASE + (phys & (PAGE_SIZE - 1)));
    cap = hpet_base[HPET_CAP];
    if (!(cap >> 32) || (cap >> 32) > 100000000ULL) {
        hpet_base = NULL;
        return;
    }

    conf = hpet_base[HPET_CONF] & ~3ULL;
    hpet_base[HPET_CONF] = conf;
    hpet_base[HPET_COUNTER] = 0;
    hpet_base[HPET_CONF] = conf | 1;
    for (spins = 0; spins < 1000000 && !hpet_base[HPET_COUNTER]; spins++)
        __asm__ volatile ("pause");
    if (!hpet_base[HPET_COUNTER]) {
        hpet_base = NULL;
        return;
    }

    hpet_wide = (cap >> 13) & 1;
    __atomic_store_n(&hpet_period_fs, cap >> 32, __ATOMIC_RELEASE);
    KERNEL_INIT_LOG("HPET: %llu Hz, %u-bit, %u timers\n",
                    (unsigned long long)(1000000000000000ULL / (cap >> 32)),
                    hpet_wide ? 64 : 32, (unsigned)((cap >> 8) & 0x1F) + 1);
}

int hpet_available(void) {
    return __atomic_load_n(&hpet_period_fs, __ATOMIC_ACQUIRE) != 0;
}

static uint64_t hpet_sample_narrow(void) {
    uint64_t flags, reference, elapsed, estimate, now, delta, wraps;

    __asm__ volatile("pushfq; popq %0; cli" : "=r"(flags) : : "memory");
    spin_lock(&hpet_lock);
    reference = tsc_available() ? tsc_get_ns() : 0;
    now = (uint32_t)hpet_base[HPET_COUNTER];
    delta = (uint32_t)(now - hpet_last);
    if (reference && hpet_reference && reference >= hpet_reference) {
        elapsed = reference - hpet_reference;
        estimate = (uint64_t)((__uint128_t)elapsed * 1000000 / hpet_period_fs);
        if (estimate > delta) {
            wraps = (estimate - delta) >> 32;
            if (((estimate - delta) & UINT32_MAX) >= (1ULL << 31)) wraps++;
            delta += wraps << 32;
        }
    }
    hpet_reference = reference;
    hpet_last += delta;
    now = hpet_last;
    spin_unlock(&hpet_lock);
    __asm__ volatile("pushq %0; popfq" : : "r"(flags) : "memory", "cc");
    return now;
}

void hpet_tick(void) {
    if (hpet_available() && !hpet_wide && !tsc_available()) hpet_sample_narrow();
}

uint64_t hpet_resolution_ns(void) {
    return (__atomic_load_n(&hpet_period_fs, __ATOMIC_ACQUIRE) + 999999) / 1000000;
}

uint64_t hpet_get_ns(void) {
    uint64_t now;

    if (!hpet_available()) return 0;
    now = hpet_wide ? hpet_base[HPET_COUNTER] : hpet_sample_narrow();
    return (uint64_t)((__uint128_t)now * hpet_period_fs / 1000000ULL);
}
