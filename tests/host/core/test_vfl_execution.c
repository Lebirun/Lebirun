#include <string.h>

#include "host.h"
#include "vfl_priv.h"

static uint8_t memory[4096];
static uint8_t dirty_bitmap;
static vfl_mem_slot_t slot = {
    .size = sizeof(memory), .host_mem = memory, .flags = VFL_MEM_FLAG_RWX,
    .dirty = &dirty_bitmap, .dirty_pages = 1
};
static vfl_vm_t vm = {.tlb_epoch = 1, .mem_slots = &slot, .nr_mem_slots = 1};
static vfl_vcpu_t cpu;
static vfl_run_t run;

void descriptor_ready_notify(void)
{
    assert(0);
}

void *__wrap_vfl_pages_alloc(uint64_t pages)
{
    (void)pages;
    assert(0);
    return NULL;
}

void __wrap_vfl_pages_free(void *memory, uint64_t pages)
{
    (void)memory;
    (void)pages;
    assert(0);
}

uint64_t pit_get_uptime_us(void)
{
    return 0;
}

static void load_program(const uint8_t *program, size_t size)
{
    memset(&cpu, 0, sizeof(cpu));
    memset(&run, 0, sizeof(run));
    memset(memory, 0, sizeof(memory));
    dirty_bitmap = 0;
    memcpy(memory, program, size);
    cpu.sregs.cr0 = 1;
    cpu.regs.rflags = 2;
}

static void test_vfl_sse_arithmetic_and_blend(void)
{
    const uint8_t program[] = {
        0x0f, 0x58, 0xc1,
        0x66, 0x0f, 0xfe, 0xd3,
        0x66, 0x0f, 0x3a, 0x0e, 0xe5, 0xaa
    };
    float a[4] = {1.0f, -2.0f, 0.5f, 16.0f};
    const float b[4] = {3.0f, 1.0f, 0.5f, -4.0f};
    const float sums[4] = {4.0f, -1.0f, 1.0f, 12.0f};
    uint32_t c[4] = {UINT32_MAX, 5, 0x80000000u, 42};
    const uint32_t d[4] = {2, 3, 0x80000000u, 1};
    const uint32_t added[4] = {1, 8, 0, 43};
    uint16_t e[8] = {1, 2, 3, 4, 5, 6, 7, 8};
    const uint16_t f[8] = {10, 20, 30, 40, 50, 60, 70, 80};
    const uint16_t blended[8] = {1, 20, 3, 40, 5, 60, 7, 80};

    load_program(program, sizeof(program));
    memcpy(&cpu.fpu.xmm[0], a, sizeof(a));
    memcpy(&cpu.fpu.xmm[1], b, sizeof(b));
    memcpy(&cpu.fpu.xmm[2], c, sizeof(c));
    memcpy(&cpu.fpu.xmm[3], d, sizeof(d));
    memcpy(&cpu.fpu.xmm[4], e, sizeof(e));
    memcpy(&cpu.fpu.xmm[5], f, sizeof(f));
    assert(vfl_step(&vm, &cpu, &run) == 0 && cpu.regs.rip == 3);
    assert(memcmp(&cpu.fpu.xmm[0], sums, sizeof(sums)) == 0);
    assert(vfl_step(&vm, &cpu, &run) == 0 && cpu.regs.rip == 7);
    assert(memcmp(&cpu.fpu.xmm[2], added, sizeof(added)) == 0);
    assert(vfl_step(&vm, &cpu, &run) == 0 && cpu.regs.rip == sizeof(program));
    assert(memcmp(&cpu.fpu.xmm[4], blended, sizeof(blended)) == 0);
}

static void test_vfl_avx_shuffles_each_lane_and_zeroes_upper(void)
{
    const uint8_t program[] = {0xc4, 0xe2, 0x75, 0x00, 0xc2, 0xc5, 0xf8, 0x77};
    const uint8_t a[16] = {1, 2, 3, 4, [15] = 16};
    const uint8_t b[16] = {21, 22, 23, 24, [15] = 36};
    const uint8_t mask[16] = {15, 2, 0x80, 0};
    const uint8_t lower[16] = {16, 3, 0, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1};
    const uint8_t upper[16] = {36, 23, 0, 21, 21, 21, 21, 21, 21, 21, 21, 21, 21, 21, 21, 21};
    const uint8_t zero[16] = {0};

    load_program(program, sizeof(program));
    memcpy(&cpu.fpu.xmm[1], a, sizeof(a));
    memcpy(&cpu.fpu.xmm[2], mask, sizeof(mask));
    memcpy(&cpu.fpu.ymm_hi[1], b, sizeof(b));
    memcpy(&cpu.fpu.ymm_hi[2], mask, sizeof(mask));
    assert(vfl_step(&vm, &cpu, &run) == 0 && cpu.regs.rip == 5);
    assert(memcmp(&cpu.fpu.xmm[0], lower, sizeof(lower)) == 0);
    assert(memcmp(&cpu.fpu.ymm_hi[0], upper, sizeof(upper)) == 0);
    assert(vfl_step(&vm, &cpu, &run) == 0 && cpu.regs.rip == sizeof(program));
    assert(memcmp(&cpu.fpu.xmm[0], lower, sizeof(lower)) == 0);
    assert(memcmp(&cpu.fpu.ymm_hi[0], zero, sizeof(zero)) == 0);
}

static void test_vfl_x87_stack_sum_and_store(void)
{
    const uint8_t program[] = {0xdb, 0xe3, 0xd9, 0xe8, 0xd9, 0xe8, 0xde, 0xc1, 0xd9, 0x18};
    const size_t destination = 256;
    float result;
    size_t i;

    load_program(program, sizeof(program));
    cpu.regs.rax = destination;
    for (i = 0; i < sizeof(program); i += 2)
        assert(vfl_step(&vm, &cpu, &run) == 0 && cpu.regs.rip == i + 2);
    memcpy(&result, memory + destination, sizeof(result));
    assert(result == 2.0f && cpu.fpu.ftw == 0xffff && dirty_bitmap == 1);
}

static void test_vfl_instruction_fetch_permission(void)
{
    const uint8_t program[] = {0x90};

    load_program(program, sizeof(program));
    slot.flags = VFL_MEM_FLAG_READ | VFL_MEM_FLAG_WRITE;
    assert(vfl_step(&vm, &cpu, &run) == 1 && cpu.regs.rip == 0);
    assert(run.exit_reason == VFL_EXIT_EXCEPTION);
    slot.flags = VFL_MEM_FLAG_RWX;
}

static void test_vfl_cpuid_exposes_virtual_apic_id(void)
{
    const uint8_t program[] = {0x0f, 0xa2};

    load_program(program, sizeof(program));
    cpu.apic_id = 7;
    cpu.regs.rax = 0x0b;
    assert(vfl_step(&vm, &cpu, &run) == 0 && cpu.regs.rip == sizeof(program));
    assert(cpu.regs.rax == 0 && cpu.regs.rbx == 1);
    assert(cpu.regs.rcx == 0x100 && cpu.regs.rdx == 7);
}

static void test_vfl_real_mode_interrupt_return(void)
{
    const uint8_t program[] = {0xcf};
    const uint8_t stack[] = {0x34, 0x12, 0x20, 0, 0x02, 0x02};

    load_program(program, sizeof(program));
    cpu.sregs.cr0 = 0;
    cpu.regs.rsp = 256;
    memcpy(memory + cpu.regs.rsp, stack, sizeof(stack));
    assert(vfl_step(&vm, &cpu, &run) == 0);
    assert(cpu.regs.rip == 0x1234 && cpu.regs.rsp == 256 + sizeof(stack));
    assert(cpu.sregs.cs.selector == 0x20 && cpu.sregs.cs.base == 0x200);
    assert(cpu.regs.rflags == 0x202);
}

int main(void)
{
    RUN(test_vfl_sse_arithmetic_and_blend);
    RUN(test_vfl_avx_shuffles_each_lane_and_zeroes_upper);
    RUN(test_vfl_x87_stack_sum_and_store);
    RUN(test_vfl_instruction_fetch_permission);
    RUN(test_vfl_cpuid_exposes_virtual_apic_id);
    RUN(test_vfl_real_mode_interrupt_return);
    return 0;
}
