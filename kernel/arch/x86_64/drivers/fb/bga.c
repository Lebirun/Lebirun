#include <lebirun/drivers/fb/bga.h>
#include <lebirun/common.h>
#include <lebirun/pci.h>
#include <stdint.h>

static inline void outl(uint16_t port, uint32_t value) {
    __asm__ __volatile__("outl %0, %1" : : "a"(value), "Nd"(port));
}

static inline uint32_t inl(uint16_t port) {
    uint32_t ret;
    __asm__ __volatile__("inl %1, %0" : "=a"(ret) : "Nd"(port));
    return ret;
}

static inline uint16_t inw(uint16_t port) {
    uint16_t ret;
    __asm__ __volatile__("inw %1, %0" : "=a"(ret) : "Nd"(port));
    return ret;
}

enum {
    VBE_DISPI_IOPORT_INDEX = 0x01CE,
    VBE_DISPI_IOPORT_DATA = 0x01CF,

    VBE_DISPI_INDEX_ID = 0,
    VBE_DISPI_INDEX_XRES = 1,
    VBE_DISPI_INDEX_YRES = 2,
    VBE_DISPI_INDEX_BPP = 3,
    VBE_DISPI_INDEX_ENABLE = 4,
    VBE_DISPI_INDEX_BANK = 5,
    VBE_DISPI_INDEX_VIRT_WIDTH = 6,
    VBE_DISPI_INDEX_VIRT_HEIGHT = 7,
    VBE_DISPI_INDEX_X_OFFSET = 8,
    VBE_DISPI_INDEX_Y_OFFSET = 9,
    VBE_DISPI_INDEX_VIDEO_MEMORY_64K = 0x0A,

    VBE_DISPI_DISABLED = 0x00,
    VBE_DISPI_ENABLED = 0x01,
    VBE_DISPI_LFB_ENABLED = 0x40,
    VBE_DISPI_NOCLEARMEM = 0x80,

    VBE_DISPI_ID0 = 0xB0C0,
    VBE_DISPI_ID5 = 0xB0C5,

    PCI_CONFIG_ADDRESS = 0x0CF8,
    PCI_CONFIG_DATA = 0x0CFC,

    PCI_VGA_CLASS = 0x0300,
    PCI_VENDOR_VMWARE = 0x15AD,
    PCI_VENDOR_VIRTIO = 0x1AF4,
    PCI_VENDOR_CIRRUS = 0x1013
};

static int bga_cached = -1;

static inline void bga_write(uint16_t index, uint16_t value) {
    outw(VBE_DISPI_IOPORT_INDEX, index);
    outw(VBE_DISPI_IOPORT_DATA, value);
}

static inline uint16_t bga_read(uint16_t index) {
    outw(VBE_DISPI_IOPORT_INDEX, index);
    return inw(VBE_DISPI_IOPORT_DATA);
}

int bga_is_available(void) {
    uint16_t id;
    uint16_t readback;

    if (bga_cached >= 0) return bga_cached;

    id = bga_read(VBE_DISPI_INDEX_ID);
    if (id < VBE_DISPI_ID0 || id > VBE_DISPI_ID5) {
        bga_cached = 0;
        return 0;
    }

    bga_write(VBE_DISPI_INDEX_ID, VBE_DISPI_ID5);
    readback = bga_read(VBE_DISPI_INDEX_ID);
    if (readback < VBE_DISPI_ID0 || readback > VBE_DISPI_ID5) {
        bga_cached = 0;
        return 0;
    }

    bga_cached = 1;
    return 1;
}

uint64_t bga_get_vram_bytes(void) {
    uint16_t blocks64k;
    if (!bga_is_available()) return 0;
    blocks64k = bga_read(VBE_DISPI_INDEX_VIDEO_MEMORY_64K);
    if (blocks64k == 0) return 0;
    return (uint64_t)blocks64k * 64u * 1024u;
}

static uint32_t bga_pci_read(uint8_t bus, uint8_t slot, uint8_t func, uint8_t offset) {
    uint32_t address;
    address = (uint32_t)(1u << 31)
            | ((uint32_t)bus << 16)
            | ((uint32_t)(slot & 0x1F) << 11)
            | ((uint32_t)(func & 0x07) << 8)
            | ((uint32_t)offset & 0xFC);
    outl(PCI_CONFIG_ADDRESS, address);
    return inl(PCI_CONFIG_DATA);
}

uint64_t KERNEL_INIT bga_get_lfb_base(void) {
    uint32_t i;
    uint32_t bdf;
    uint32_t bar, upper, offset;
    uint16_t vendor;

    for (i = 0; pci_get(i, &bdf) == 0; i++) {
        if ((uint16_t)(bga_pci_read(PCI_BUS(bdf), PCI_SLOT(bdf), PCI_FUNC(bdf),
                                    0x08) >> 16) != PCI_VGA_CLASS)
            continue;
        vendor = (uint16_t)bga_pci_read(PCI_BUS(bdf), PCI_SLOT(bdf),
                                        PCI_FUNC(bdf), 0x00);
        if (vendor == PCI_VENDOR_VIRTIO || vendor == PCI_VENDOR_CIRRUS)
            continue;
        offset = vendor == PCI_VENDOR_VMWARE ? 0x14 : 0x10;
        bar = bga_pci_read(PCI_BUS(bdf), PCI_SLOT(bdf), PCI_FUNC(bdf), offset);
        if (bar & 0x1) return 0;
        upper = (bar & 6) == 4 ?
            bga_pci_read(PCI_BUS(bdf), PCI_SLOT(bdf), PCI_FUNC(bdf), offset + 4) : 0;
        return (uint64_t)upper << 32 | (bar & 0xFFFFFFF0u);
    }
    return 0;
}

int bga_set_mode(uint16_t width, uint16_t height, uint16_t bpp, uint64_t *out_pitch) {
    static const uint16_t registers[] = {
        VBE_DISPI_INDEX_XRES, VBE_DISPI_INDEX_YRES, VBE_DISPI_INDEX_BPP,
        VBE_DISPI_INDEX_VIRT_WIDTH, VBE_DISPI_INDEX_VIRT_HEIGHT,
        VBE_DISPI_INDEX_X_OFFSET, VBE_DISPI_INDEX_Y_OFFSET,
    };
    uint16_t saved[sizeof(registers) / sizeof(registers[0])];
    uint16_t old_enable;
    unsigned int i;
    uint16_t got_w;
    uint16_t got_h;
    uint16_t got_bpp;
    uint16_t virt_w;
    uint64_t bytespp;
    volatile uint64_t delay;
    if (!bga_is_available()) return -1;
    if (width == 0 || height == 0) return -2;
    if (bpp != 32 && bpp != 24 && bpp != 16 && bpp != 15 && bpp != 8) return -2;

    old_enable = bga_read(VBE_DISPI_INDEX_ENABLE);
    for (i = 0; i < sizeof(registers) / sizeof(registers[0]); i++)
        saved[i] = bga_read(registers[i]);
    bga_write(VBE_DISPI_INDEX_ENABLE, VBE_DISPI_DISABLED);
    for (delay = 0; delay < 100000; delay++) {
        asm volatile("pause");
    }
    bga_write(VBE_DISPI_INDEX_XRES, width);
    bga_write(VBE_DISPI_INDEX_YRES, height);
    bga_write(VBE_DISPI_INDEX_BPP, bpp);
    bga_write(VBE_DISPI_INDEX_VIRT_WIDTH, width);
    bga_write(VBE_DISPI_INDEX_VIRT_HEIGHT, height);
    bga_write(VBE_DISPI_INDEX_X_OFFSET, 0);
    bga_write(VBE_DISPI_INDEX_Y_OFFSET, 0);
    bga_write(VBE_DISPI_INDEX_ENABLE, (uint16_t)(VBE_DISPI_ENABLED | VBE_DISPI_LFB_ENABLED | VBE_DISPI_NOCLEARMEM));
    for (delay = 0; delay < 200000; delay++) {
        asm volatile("pause");
    }

    got_w = bga_read(VBE_DISPI_INDEX_XRES);
    got_h = bga_read(VBE_DISPI_INDEX_YRES);
    got_bpp = bga_read(VBE_DISPI_INDEX_BPP);
    virt_w = bga_read(VBE_DISPI_INDEX_VIRT_WIDTH);

    if (got_w != width || got_h != height || got_bpp != bpp || virt_w < width) {
        bga_write(VBE_DISPI_INDEX_ENABLE, VBE_DISPI_DISABLED);
        for (i = 0; i < sizeof(registers) / sizeof(registers[0]); i++)
            bga_write(registers[i], saved[i]);
        bga_write(VBE_DISPI_INDEX_ENABLE, old_enable | VBE_DISPI_NOCLEARMEM);
        return -3;
    }

    if (out_pitch) {
        bytespp = (bpp + 7u) / 8u;
        *out_pitch = (uint64_t)virt_w * bytespp;
    }

    return 0;
}
