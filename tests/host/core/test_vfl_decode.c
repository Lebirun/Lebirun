#include "vfl_priv.h"

#include "host.h"

static void test_vfl_byte_arithmetic_matches_cpu(void)
{
    const uint64_t arithmetic_flags = 0x8d5;
    const uint64_t interrupt = 1u << 9;
    vfl_vcpu_t vcpu = {0};
    uint64_t carry;
    uint64_t flags;
    uint8_t expected;
    unsigned a;
    unsigned b;

    for (a = 0; a <= UINT8_MAX; a++) {
        for (b = 0; b <= UINT8_MAX; b++) {
            for (carry = 0; carry <= 1; carry++) {
                vcpu.lazy_enabled = (a ^ b) & 1;
                expected = (uint8_t)a;
                __asm__ volatile ("btq $0, %[carry]; adcb %[b], %[result]; pushfq; popq %[flags]"
                                  : [result] "+q"(expected), [flags] "=r"(flags)
                                  : [carry] "r"(carry), [b] "q"((uint8_t)b)
                                  : "cc", "memory");
                vcpu.regs.rflags = interrupt | carry;
                assert(vfl_do_alu(&vcpu, VFL_RMW_ADC, a, b, 1) == expected);
                vfl_flags_sync(&vcpu);
                assert((vcpu.regs.rflags & arithmetic_flags) == (flags & arithmetic_flags));
                assert(vcpu.regs.rflags & interrupt);

                expected = (uint8_t)a;
                __asm__ volatile ("btq $0, %[carry]; sbbb %[b], %[result]; pushfq; popq %[flags]"
                                  : [result] "+q"(expected), [flags] "=r"(flags)
                                  : [carry] "r"(carry), [b] "q"((uint8_t)b)
                                  : "cc", "memory");
                vcpu.regs.rflags = interrupt | carry;
                assert(vfl_do_alu(&vcpu, VFL_RMW_SBB, a, b, 1) == expected);
                vfl_flags_sync(&vcpu);
                assert((vcpu.regs.rflags & arithmetic_flags) == (flags & arithmetic_flags));
                assert(vcpu.regs.rflags & interrupt);
            }
        }
    }
}

static void test_vfl_lazy_carry_and_register_bytes(void)
{
    vfl_vcpu_t vcpu = {0};

    vcpu.lazy_enabled = 1;
    assert(vfl_do_alu(&vcpu, VFL_RMW_ADD, UINT64_MAX, 1, 8) == 0);
    assert(vfl_do_alu(&vcpu, VFL_RMW_ADC, 5, 6, 8) == 12);
    vfl_flags_sync(&vcpu);
    assert(!vfl_cond(&vcpu, 2));
    assert(!vfl_cond(&vcpu, 4));

    vcpu.regs.rax = 0xaabb;
    vcpu.regs.rsp = 0xccdd;
    assert(vfl_read_reg(&vcpu, 4, 0, 1) == 0xaa);
    assert(vfl_read_reg(&vcpu, 4, 1, 1) == 0xdd);
    vfl_write_reg(&vcpu, 4, 0, 1, 0x12);
    vfl_write_reg(&vcpu, 4, 1, 1, 0x34);
    assert(vcpu.regs.rax == 0x12bb && vcpu.regs.rsp == 0xcc34);
}

static void test_vfl_effective_addresses(void)
{
    vfl_vcpu_t vcpu = {0};
    vfl_ea_t addr;
    uint8_t rip_disp[15] = {0xf0, 0xff, 0xff, 0xff};
    uint8_t sib_and_disp[15] = {0x95, 0xf0};
    uint8_t disp[15] = {3};
    int pos;

    vcpu.sregs.cr0 = 0x80000001u;
    vcpu.sregs.efer = 0x400;
    pos = 0;
    assert(vfl_decode_ea(&vcpu, rip_disp, &pos, 0, 5, 8, -1, 0, 0, &addr) == 0);
    assert(pos == 4 && addr.rip_rel && addr.disp == -16);
    pos = 12;
    assert(vfl_decode_ea(&vcpu, rip_disp, &pos, 0, 5, 8, -1, 0, 0, &addr) == -1);
    assert(pos == 12);

    vcpu.sregs.fs.base = 0x10000;
    vcpu.regs.r13 = 0x1230;
    vcpu.regs.r10 = 7;
    pos = 0;
    assert(vfl_decode_ea(&vcpu, sib_and_disp, &pos, 1, 4, 8, 4, 1, 1, &addr) == 0);
    assert(pos == 2 && !addr.rip_rel && !addr.is_reg && addr.addr == 0x1123c);
    assert(vfl_decode_ea(&vcpu, disp, &pos, 3, 5, 8, -1, 1, 0, &addr) == 0);
    assert(pos == 2 && addr.is_reg && addr.reg == 13);

    vcpu.sregs.cr0 = 0;
    vcpu.sregs.ss.selector = 0x1234;
    vcpu.regs.rbp = 0xfffe;
    vcpu.regs.rsi = 5;
    pos = 0;
    assert(vfl_decode_ea(&vcpu, disp, &pos, 1, 2, 2, -1, 0, 0, &addr) == 0);
    assert(pos == 1 && addr.addr == 0x12346);
}

int main(void)
{
    RUN(test_vfl_byte_arithmetic_matches_cpu);
    RUN(test_vfl_lazy_carry_and_register_bytes);
    RUN(test_vfl_effective_addresses);
    return 0;
}
