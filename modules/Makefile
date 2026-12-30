HOST = x86_64-elf

CC = $(HOST)-gcc
LD = $(HOST)-ld
OBJCOPY = $(HOST)-objcopy
NM = $(HOST)-nm

SYSROOT = ../sysroot
KERNEL_INCLUDE = ../kernel/include
KERNEL_ARCH = ../kernel/arch/x86_64
OUTDIR = out

CFLAGS = -Wall -Wextra -nostdlib -ffreestanding -fno-builtin \
         -fno-stack-protector -mcmodel=kernel -fno-pic -Os \
         -mno-red-zone -mno-mmx -mno-sse -mno-sse2 \
         -ffunction-sections -fdata-sections \
         -fno-asynchronous-unwind-tables -fno-unwind-tables

CPPFLAGS = -nostdinc -isystem $(SYSROOT)/usr/include -I$(KERNEL_INCLUDE)

include ../kernel/lebconfig.mk

CONFIG_MODULE_LEBTLS := $(call read_bool,MODULE_LEBTLS)
CONFIG_MODULE_I2C := $(if $(filter 1,$(CONFIG_DRIVER_DW_I2C_MODULE)),$(CONFIG_DRIVER_I2C_HID),0)

modules-$(if $(filter 1,$(CONFIG_DRIVER_NET)),$(CONFIG_MODULE_IPV67),0) += ipv67
modules-$(if $(filter 1,$(CONFIG_DRIVER_NET)),$(CONFIG_MODULE_LEBTLS),0) += lebtls
modules-$(CONFIG_DRIVER_AHCI_MODULE) += ahci
modules-$(CONFIG_DRIVER_NVME_MODULE) += nvme
modules-$(CONFIG_DRIVER_XHCI_MODULE) += xhci
modules-$(CONFIG_MODULE_I2C) += i2c
modules-$(CONFIG_DRIVER_NET_E1000_MODULE) += e1000
modules-$(CONFIG_DRIVER_NET_VIRTIO_MODULE) += virtio_net

ipv67_OBJS = $(addprefix $(OUTDIR)/ipv67/, \
	state.o crypto.o context.o address.o peers.o routing.o asn.o \
	discovery.o rx4.o rx6.o control.o syscall.o module.o)

lebtls_OBJS = $(addprefix $(OUTDIR)/lebtls/, \
	lebtls.o record.o hkdf.o handshake.o traffic.o aead.o x25519.o \
	p256.o p384.o verify.o ca.o pqc/fips202.o pqc/mlkem.o pqc/mldsa.o)

DRV = $(OUTDIR)/kernel
ahci_OBJS = $(DRV)/drivers/sata/ahci.o
nvme_OBJS = $(DRV)/drivers/nvme/nvme.o
xhci_OBJS = $(DRV)/drivers/usb/xhci.o \
	$(if $(filter 1,$(CONFIG_DRIVER_USB_HID_KBD)),$(DRV)/drivers/usb/hid-kbd.o) \
	$(if $(filter 1,$(CONFIG_DRIVER_USB_HID_MOUSE)),$(DRV)/drivers/usb/hid-mouse.o) \
	$(if $(filter 1,$(CONFIG_DRIVER_USB_STORAGE)),$(DRV)/drivers/usb/usb-storage.o)
i2c_OBJS = $(DRV)/acpi_scan.o $(DRV)/drivers/i2c/dw-i2c.o $(DRV)/drivers/i2c/i2c-hid.o
e1000_OBJS = $(DRV)/drivers/net/e1000/e1000.o
virtio_net_OBJS = $(DRV)/drivers/net/virtio_net/virtio_net.o

MODULES = $(if $(filter 1,$(CONFIG_KERNEL_LKE)),$(modules-1))
ALL_MODULES = $(modules-0) $(modules-1)
LKE_FILES = $(addprefix $(OUTDIR)/,$(addsuffix .lke,$(MODULES)))
LKE_EXPORTS = $(OUTDIR)/lke-exports.S
SYSROOT_LKE = ../root/lib/lke

all: $(LKE_FILES)

.DELETE_ON_ERROR:
.SECONDEXPANSION:
$(OUTDIR)/%.lke: $$(if $$($$*_OBJS),$$($$*_OBJS),$(OUTDIR)/$$*.o) Makefile
	$(LD) -r -o $@ $(filter %.o,$^)
	$(OBJCOPY) --set-section-flags .lke_info=readonly,contents $@

$(DRV)/%.o: $(KERNEL_ARCH)/%.c $(CONFIG_FILE) Makefile ../kernel/lebconfig.mk
	@mkdir -p $(@D)
	$(CC) -MD -MP $(CFLAGS) -Oz $(CPPFLAGS) -c $< -o $@

$(OUTDIR)/%.o: %.c $(CONFIG_FILE) Makefile ../kernel/lebconfig.mk
	@mkdir -p $(@D)
	$(CC) -MD -MP $(CFLAGS) $(CPPFLAGS) -c $< -o $@

lke-exports: $(LKE_FILES)
	@mkdir -p $(OUTDIR)
	@set -e; \
	imports="$(LKE_EXPORTS).nm.tmp"; \
	source="$(LKE_EXPORTS).tmp"; \
	trap 'rm -f "$$imports" "$$source"' EXIT; \
	: > "$$imports"; \
	if [ -n "$(strip $(LKE_FILES))" ]; then \
		$(NM) --undefined-only --format=posix $(LKE_FILES) > "$$imports"; \
	fi; \
	LC_ALL=C awk -f lke-exports.awk "$$imports" > "$$source"; \
	if ! cmp -s "$$source" "$(LKE_EXPORTS)"; then mv -f "$$source" "$(LKE_EXPORTS)"; fi

stage: all
	mkdir -p $(SYSROOT_LKE)
	rm -f $(addprefix $(SYSROOT_LKE)/,$(addsuffix .lke,$(ALL_MODULES)))
ifneq ($(strip $(LKE_FILES)),)
	cp $(LKE_FILES) $(SYSROOT_LKE)/
endif

clean:
	rm -rf $(OUTDIR)

-include $(foreach module,$(ALL_MODULES),$($(module)_OBJS:.o=.d))
-include $(wildcard $(OUTDIR)/*.d)

.PHONY: all lke-exports stage clean
