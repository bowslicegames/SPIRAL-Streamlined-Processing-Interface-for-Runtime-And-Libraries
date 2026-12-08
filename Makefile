# Spiral - build system
#
#   make          build the bootable image (build/spiral.elf)
#   make run      boot it on spiral-vm (KVM) with the serial console on stdio
#   make test     build with the self-test and run it headlessly
#   make vmm      build the first-party KVM loader/VMM (tools/spiral-vm.c)
#   make clean    remove build output

CC      ?= gcc
HOSTCC  ?= cc
LD      ?= ld
OBJCOPY ?= objcopy
PYTHON  ?= python3

# The release version lives in one header so the x86_64 and arm64 images cannot
# drift from the kernel they contain.
SPIRAL_VERSION := $(shell sed -n 's/^#define SPIRAL_VERSION "\(.*\)"/\1/p' kernel/include/version.h)

# The first-party machine: a small KVM loader/VMM instead of QEMU.  QEMU is
# still used for the ISO/UEFI boot test, the e1000 NIC, AHCI/NVMe persistence
# tests and the graphical window, which spiral-vm does not implement yet.
VMM := build/spiral-vm

APPS_TAR ?=
# Set GRUB_LIB to a non-system GRUB module prefix (for example an extracted
# grub-pc-bin/grub-efi-amd64-bin tree).  Empty uses /usr/lib/grub.
GRUB_LIB ?= /usr/lib/grub
# The fw_cfg inbox is a different build (the code is compiled out otherwise),
# so it gets its own object tree instead of silently reusing the stub.
BUILD   := $(if $(APPS_TAR),build-fwcfg,build)
# Stack canaries use a global guard because kernel mode has no TLS block;
# stackprotect.c seeds it from the CPU generator after arch_init().
CFLAGS  += -m64 -std=gnu11 -O2 -g \
           -march=x86-64 -mtune=generic \
           -ffreestanding -fno-builtin -fno-pic -fno-pie \
           -fstack-protector-strong \
           -mstack-protector-guard=global \
           -mstack-protector-guard-symbol=__stack_chk_guard \
           -fno-asynchronous-unwind-tables \
           -fno-unwind-tables -mgeneral-regs-only -mno-red-zone \
           -Wall -Wextra -Wno-unused-parameter -Wno-sign-compare \
           -I kernel/include -MMD -MP $(CFLAGS_EXTRA)

# The fw_cfg host inbox is a QEMU development convenience, not a platform
# assumption: only an explicit APPS_TAR build compiles the port accesses in.
ifneq ($(APPS_TAR),)
CFLAGS += -DSPIRAL_FWCFG
endif
ASFLAGS := -m64 -g

USER_CFLAGS := -m64 -O2 -g -march=x86-64 -mtune=generic \
               -ffreestanding -fno-builtin -nostdlib -static \
               -fno-pie -no-pie \
               -fstack-protector-strong \
               -mstack-protector-guard=global \
               -mstack-protector-guard-symbol=__stack_chk_guard \
               -fno-asynchronous-unwind-tables -mno-red-zone -Wall -Wextra

KSRCS   := $(sort $(wildcard kernel/*.c))
KOBJS   := $(patsubst kernel/%.c,$(BUILD)/%.o,$(KSRCS))
KDEPS   := $(KOBJS:.o=.d)

ROOT     := $(BUILD)/root
INITRD   := $(BUILD)/initrd.tar
INITROBJ := $(BUILD)/initrd.o
K64      := $(BUILD)/kernel64.elf
K64BIN   := $(BUILD)/kernel64.bin
K64OBJ   := $(BUILD)/kernel64_blob.o
IMAGE    := $(BUILD)/spiral.elf

# Recursive, not immediate: the boot-chain blob names are defined below.
OBJS64  = $(BUILD)/boot64.o $(BUILD)/isr.o $(KOBJS) $(INITROBJ) \
          $(BOOTMBR_OBJ) $(BOOTMENU_OBJ) $(BOOTSHIM_OBJ)

STATIC_SRC := $(sort $(shell find initrd -type f))
STATIC_DST := $(patsubst initrd/%,$(ROOT)/%,$(STATIC_SRC))
USER_BINS  := $(ROOT)/bin/hello $(ROOT)/bin/fault $(ROOT)/bin/kaccess $(ROOT)/bin/wx $(ROOT)/bin/forkdemo $(ROOT)/bin/tls \
	$(ROOT)/bin/forkfd $(ROOT)/bin/fpu $(ROOT)/bin/waitdemo $(ROOT)/bin/socktest $(ROOT)/bin/fsio \
	$(ROOT)/bin/yielddemo $(ROOT)/bin/smash $(ROOT)/bin/exectest $(ROOT)/bin/credtest \
              $(ROOT)/bin/hello.exe $(ROOT)/bin/hello.macho $(ROOT)/apps/hello.apk \
              $(ROOT)/apps/ios-demo/hello-ios

.PHONY: all boot arm64 arm64-run test-arm64 vmm run run-disk disk gui gui-disk test test-nic test-wifi test-install test-storage test-restore test-net test-net-rtl test-fwcfg test-iso iso clean user initrd

all: $(IMAGE)

# A bootable hybrid ISO through GRUB, independent of QEMU's -kernel loader.
# scripts/mkiso.sh writes both El Torito entries: a BIOS core that reads the
# CD and a standalone x86_64-efi GRUB in a FAT boot image for UEFI.
iso: $(IMAGE)
	IMAGE=$(IMAGE) BUILD=$(BUILD) GRUB_LIB=$(GRUB_LIB) scripts/mkiso.sh

test-iso: iso
	ISO=$(BUILD)/spiral.iso scripts/iso-test.sh

-include $(KDEPS)

$(BUILD):
	@mkdir -p $(BUILD)

$(BUILD)/%.o: kernel/%.c | $(BUILD)
	$(CC) $(CFLAGS) -c $< -o $@

$(BUILD)/%.o: kernel/%.S | $(BUILD)
	$(CC) $(ASFLAGS) -c $< -o $@

$(BUILD)/boot32.o: kernel/boot32.S | $(BUILD)
	$(CC) -m32 -c $< -o $@

# --- userspace test payloads ------------------------------------------------

$(ROOT)/bin/hello: user/hello.c user/start.S | $(BUILD)
	@mkdir -p $(ROOT)/bin
	$(CC) $(USER_CFLAGS) user/start.S user/hello.c -o $@ -Wl,-e,_start

$(ROOT)/bin/fault: user/fault.c user/start.S | $(BUILD)
	@mkdir -p $(ROOT)/bin
	$(CC) $(USER_CFLAGS) user/start.S user/fault.c -o $@ -Wl,-e,_start

$(ROOT)/bin/kaccess: user/kaccess.c user/start.S | $(BUILD)
	@mkdir -p $(ROOT)/bin
	$(CC) $(USER_CFLAGS) user/start.S user/kaccess.c -o $@ -Wl,-e,_start

$(ROOT)/bin/wx: user/wx.c user/start.S | $(BUILD)
	@mkdir -p $(ROOT)/bin
	$(CC) $(USER_CFLAGS) user/start.S user/wx.c -o $@ -Wl,-e,_start

$(ROOT)/bin/forkdemo: user/forkdemo.c user/start.S | $(BUILD)
	@mkdir -p $(ROOT)/bin
	$(CC) $(USER_CFLAGS) user/start.S user/forkdemo.c -o $@ -Wl,-e,_start

$(ROOT)/bin/tls: user/tls.c user/start.S | $(BUILD)
	@mkdir -p $(ROOT)/bin
	$(CC) $(USER_CFLAGS) user/start.S user/tls.c -o $@ -Wl,-e,_start

$(ROOT)/bin/forkfd: user/forkfd.c user/start.S | $(BUILD)
	@mkdir -p $(ROOT)/bin
	$(CC) $(USER_CFLAGS) user/start.S user/forkfd.c -o $@ -Wl,-e,_start

$(ROOT)/bin/fpu: user/fpu.c user/start.S | $(BUILD)
	@mkdir -p $(ROOT)/bin
	$(CC) $(USER_CFLAGS) user/start.S user/fpu.c -o $@ -Wl,-e,_start

$(ROOT)/bin/waitdemo: user/waitdemo.c user/start.S | $(BUILD)
	@mkdir -p $(ROOT)/bin
	$(CC) $(USER_CFLAGS) user/start.S user/waitdemo.c -o $@ -Wl,-e,_start

$(ROOT)/bin/socktest: user/socktest.c user/start.S | $(BUILD)
	@mkdir -p $(ROOT)/bin
	$(CC) $(USER_CFLAGS) user/start.S user/socktest.c -o $@ -Wl,-e,_start

# Generic rule for user-space test programs; the explicit rules above predate
# it and still win for their names.
$(ROOT)/bin/%: user/%.c user/start.S | $(BUILD)
	@mkdir -p $(ROOT)/bin
	$(CC) $(USER_CFLAGS) user/start.S $< -o $@ -Wl,-e,_start

$(ROOT)/bin/hello.exe: tools/mkpe.py | $(BUILD)
	@mkdir -p $(ROOT)/bin
	$(PYTHON) tools/mkpe.py $@

$(ROOT)/bin/hello.macho: tools/mkmacho.py | $(BUILD)
	@mkdir -p $(ROOT)/bin
	$(PYTHON) tools/mkmacho.py $@

$(ROOT)/apps/hello.apk: tools/mkdex.py | $(BUILD)
	@mkdir -p $(ROOT)/apps
	$(PYTHON) tools/mkdex.py $@

$(ROOT)/apps/ios-demo/hello-ios: tools/mkios.py | $(BUILD)
	@mkdir -p $(ROOT)/apps/ios-demo
	$(PYTHON) tools/mkios.py $@

$(ROOT)/%: initrd/% | $(BUILD)
	@mkdir -p $(dir $@)
	cp $< $@

# --- installed-disk boot chain ----------------------------------------------
#
# The live ISO boots through GRUB.  An installed disk cannot, so the installer
# writes these three images into a raw boot partition: a 16-bit MBR that loads
# the menu, the menu itself, and a 32-bit shim that enters long mode at the
# kernel's link address (16 MiB).  They are linked separately and embedded in
# the kernel as binary blobs, which the installer copies to the disk.

BOOTMBR_OBJ  := $(BUILD)/bootmbr_blob.o
BOOTMENU_OBJ := $(BUILD)/bootmenu_blob.o
BOOTSHIM_OBJ := $(BUILD)/bootshim_blob.o
BOOTMBR_BIN  := $(BUILD)/bootmbr.bin
BOOTMENU_BIN := $(BUILD)/bootmenu.bin
BOOTSHIM_BIN := $(BUILD)/bootshim.bin

boot: $(BOOTMBR_BIN) $(BOOTMENU_BIN) $(BOOTSHIM_BIN)

$(BUILD)/bootmbr.elf: kernel/bootmbr.S | $(BUILD)
	$(CC) -m32 -c $< -o $(BUILD)/bootmbr.o
	$(LD) -m elf_i386 -nostdlib -Ttext 0x7c00 -e _mbr_start -o $@ $(BUILD)/bootmbr.o

$(BOOTMBR_BIN): $(BUILD)/bootmbr.elf
	$(OBJCOPY) -O binary $< $@
	@n=$$(stat -c%s $@); if [ $$n -gt 446 ]; then \
		echo "bootmbr.bin is $$n bytes; the partition table starts at 446" >&2; exit 1; fi

$(BUILD)/bootmenu.elf: kernel/bootmenu.S | $(BUILD)
	$(CC) -m32 -c $< -o $(BUILD)/bootmenu.o
	$(LD) -m elf_i386 -nostdlib -Ttext 0x8000 -e _menu_start -o $@ $(BUILD)/bootmenu.o

$(BOOTMENU_BIN): $(BUILD)/bootmenu.elf
	$(OBJCOPY) -O binary $< $@
	@n=$$(stat -c%s $@); if [ $$n -gt 8192 ]; then \
		echo "bootmenu.bin is $$n bytes; the boot partition reserves 8 KiB" >&2; exit 1; fi

$(BUILD)/bootshim.elf: kernel/bootshim.S | $(BUILD)
	$(CC) -m32 -c $< -o $(BUILD)/bootshim.o
	$(LD) -m elf_i386 -nostdlib -Ttext 0x100000 -e _shim_start -o $@ $(BUILD)/bootshim.o

$(BOOTSHIM_BIN): $(BUILD)/bootshim.elf
	$(OBJCOPY) -O binary $< $@
	@n=$$(stat -c%s $@); if [ $$n -gt 8192 ]; then \
		echo "bootshim.bin is $$n bytes; the boot partition reserves 8 KiB" >&2; exit 1; fi

$(BOOTMBR_OBJ): $(BOOTMBR_BIN)
	cd $(BUILD) && $(OBJCOPY) -I binary -O elf64-x86-64 -B i386:x86-64 \
		--rename-section .data=.bootmbr,alloc,load,readonly,data,contents \
		bootmbr.bin bootmbr_blob.o

$(BOOTMENU_OBJ): $(BOOTMENU_BIN)
	cd $(BUILD) && $(OBJCOPY) -I binary -O elf64-x86-64 -B i386:x86-64 \
		--rename-section .data=.bootmenu,alloc,load,readonly,data,contents \
		bootmenu.bin bootmenu_blob.o

$(BOOTSHIM_OBJ): $(BOOTSHIM_BIN)
	cd $(BUILD) && $(OBJCOPY) -I binary -O elf64-x86-64 -B i386:x86-64 \
		--rename-section .data=.bootshim,alloc,load,readonly,data,contents \
		bootshim.bin bootshim_blob.o

# --- initrd and kernel ------------------------------------------------------

$(INITRD): $(STATIC_DST) $(USER_BINS) tools/mkinitrd.py | $(BUILD)
	$(PYTHON) tools/mkinitrd.py $(ROOT) $@

$(INITROBJ): $(INITRD)
	cd $(BUILD) && $(OBJCOPY) -I binary -O elf64-x86-64 -B i386:x86-64 \
		--rename-section .data=.initrd,alloc,load,readonly,data,contents \
		initrd.tar initrd.o

$(K64): $(OBJS64) kernel/linker64.ld
	$(LD) -nostdlib -z max-page-size=0x1000 -T kernel/linker64.ld -o $@ $(OBJS64)

$(K64BIN): $(K64)
	$(OBJCOPY) -O binary $< $@

$(K64OBJ): $(K64BIN)
	cd $(BUILD) && $(OBJCOPY) -I binary -O elf32-i386 -B i386 \
		--rename-section .data=.kernel64 kernel64.bin kernel64_blob.o

$(IMAGE): $(BUILD)/boot32.o $(K64OBJ) kernel/linker32.ld
	$(LD) -m elf_i386 -nostdlib -T kernel/linker32.ld -o $@ \
		$(BUILD)/boot32.o $(K64OBJ)
	@printf 'image: %s (%s bytes)\n' "$@" "$$(stat -c%s $@)"

# --- arm64 bring-up ---------------------------------------------------------
#
# A separate, self-contained aarch64 kernel (arm64/) that boots on QEMU virt.
# It is not the x86_64 kernel recompiled: the x86 kernel is full of port I/O,
# descriptor tables and PC boot-chain assumptions, so the port starts with its
# own boot path, PL011, MMU, GICv2 timer and PSCI, and grows from there.
#
#   make arm64        build build-arm64/spiral-os-<version>-arm64.img
#   make arm64-run    boot it on QEMU virt with the serial console on stdio
#   make test-arm64   build and run the boot/selftest/console checks

ARM64_CROSS ?= $(shell if command -v aarch64-none-elf-gcc >/dev/null 2>&1; then \
	echo aarch64-none-elf-; else echo aarch64-linux-gnu-; fi)
ARM64_CC      := $(ARM64_CROSS)gcc
ARM64_LD      := $(ARM64_CROSS)ld
ARM64_NM      := $(ARM64_CROSS)nm
ARM64_OBJCOPY := $(ARM64_CROSS)objcopy

ARM64_BUILD := build-arm64
ARM64_KSRCS := $(sort $(wildcard arm64/*.c))
ARM64_OBJS  := $(patsubst arm64/%.c,$(ARM64_BUILD)/%.o,$(ARM64_KSRCS)) \
	$(ARM64_BUILD)/boot.o $(ARM64_BUILD)/vectors.o
ARM64_DEPS  := $(ARM64_OBJS:.o=.d)
ARM64_ELF   := $(ARM64_BUILD)/spiral-arm64.elf
ARM64_BIN   := $(ARM64_BUILD)/spiral-arm64.bin
ARM64_IMAGE := $(ARM64_BUILD)/spiral-os-$(SPIRAL_VERSION)-arm64.img

ARM64_CFLAGS := -std=gnu11 -O2 -g -march=armv8-a -mgeneral-regs-only \
	-mno-outline-atomics \
	-ffreestanding -fno-builtin -fno-pic -fno-pie \
	-fno-stack-protector -fno-asynchronous-unwind-tables -fno-unwind-tables \
	-Wall -Wextra -Wno-unused-parameter \
	-I arm64/include -I kernel/include -MMD -MP

-include $(ARM64_DEPS)

arm64: $(ARM64_IMAGE)

$(ARM64_BUILD):
	@mkdir -p $@

$(ARM64_BUILD)/%.o: arm64/%.c | $(ARM64_BUILD)
	$(ARM64_CC) $(ARM64_CFLAGS) -c $< -o $@

$(ARM64_BUILD)/%.o: arm64/%.S | $(ARM64_BUILD)
	$(ARM64_CC) $(ARM64_CFLAGS) -c $< -o $@

$(ARM64_ELF): $(ARM64_OBJS) arm64/linker.ld | $(ARM64_BUILD)
	$(ARM64_LD) -nostdlib -T arm64/linker.ld \
		-Map=$(ARM64_BUILD)/spiral-arm64.map -o $@ $(ARM64_OBJS)

$(ARM64_BIN): $(ARM64_ELF)
	$(ARM64_OBJCOPY) -O binary $< $@

$(ARM64_IMAGE): $(ARM64_BIN) $(ARM64_ELF) tools/mkarm64img.py
	@kernel_end=$$($(ARM64_NM) $(ARM64_ELF) | awk '$$3 == "_kernel_end" { print $$1; exit }'); \
	if [ -z "$$kernel_end" ]; then \
		echo "mkarm64img: _kernel_end not found in $(ARM64_ELF)" >&2; \
		exit 1; \
	fi; \
	image_size=$$((0x$$kernel_end - 0x40080000)); \
	$(PYTHON) tools/mkarm64img.py --image-size $$image_size $< $@
	@printf 'image: %s (%s bytes)\n' "$@" "$$(stat -c%s $@)"

arm64-run: $(ARM64_IMAGE)
	scripts/arm64-qemu.sh $(ARM64_IMAGE)

test-arm64: arm64
	scripts/arm64-test.sh

# --- developer conveniences -------------------------------------------------

# spiral-vm has no fw_cfg device, so the explicit APPS_TAR build keeps using
# QEMU; every other run boots on the first-party VMM.
run: $(IMAGE) $(if $(APPS_TAR),,vmm)
ifeq ($(APPS_TAR),)
	$(VMM) -kernel $(IMAGE) -m 256M -display none -serial stdio
else
	scripts/qemu.sh -kernel $(IMAGE) -display none -serial stdio $(FWCFG) \
		-no-reboot -m 256M -nic user,model=e1000
endif

# A persistent disk for /home and installed apps.  The first run formats it
# implicitly by writing the first snapshot; there is nothing to partition.
# Kept outside build/ so `make clean` cannot delete user data.
DISK ?= spiral-disk.img

# `make run APPS_TAR=/host/apps.tar` publishes a host tar as the fw_cfg inbox.
# The comma has to be a variable: inside $(if ...) a literal comma separates
# the two arguments and would truncate the option to `name=opt/spiral/apps`.
comma := ,
FWCFG := $(if $(APPS_TAR),-fw_cfg name=opt/spiral/apps$(comma)file=$(APPS_TAR))

disk:
	@mkdir -p $(BUILD)
	@test -f $(DISK) || truncate -s 32M $(DISK)
	@printf 'disk: %s (%s bytes)\n' "$(DISK)" "$$(stat -c%s $(DISK))"

run-disk: $(IMAGE) disk $(if $(APPS_TAR),,vmm)
ifeq ($(APPS_TAR),)
	$(VMM) -kernel $(IMAGE) --disk $(DISK) -m 256M -display none -serial stdio
else
	scripts/qemu.sh -kernel $(IMAGE) -drive file=$(DISK),format=raw,if=ide $(FWCFG) \
		-display none -serial stdio -no-reboot -m 256M -nic user,model=e1000
endif

# Graphical window: uses whatever display backend this QEMU was built with.
# `make gui TOUCH=/tmp/spiral-touch.sock` attaches a COM2 touch digitizer.
gui: $(IMAGE)
	@if [ -n "$(TOUCH)" ]; then \
		scripts/qemu.sh -kernel $(IMAGE) -m 256M -nic user,model=e1000 -no-reboot $(GUIARGS) $(FWCFG) \
			-chardev socket,id=touch,path=$(TOUCH),server=on,wait=off -serial chardev:touch; \
	else \
		scripts/qemu.sh -kernel $(IMAGE) -m 256M -nic user,model=e1000 -no-reboot $(GUIARGS) $(FWCFG); \
	fi

gui-disk: $(IMAGE) disk
	scripts/qemu.sh -kernel $(IMAGE) -m 256M -nic user,model=e1000 -no-reboot $(GUIARGS) $(FWCFG) \
		-drive file=$(DISK),format=raw,if=ide

# The VMM is host code, so it is built with the host compiler, not the
# freestanding kernel flags above.
vmm: $(VMM)
$(VMM): tools/spiral-vm.c
	@mkdir -p $(dir $@)
	$(HOSTCC) -O2 -g -Wall -Wextra -pthread -o $@ $<

test:
	scripts/test.sh

test-smp:
	scripts/smp-test.sh

test-nic:
	NIC=user,model=e1000 scripts/test.sh

test-wifi:
	scripts/wifi-test.sh

test-install: $(IMAGE)
	scripts/install-test.sh

test-storage: $(IMAGE)
	scripts/storage-test.sh

test-restore: $(IMAGE)
	scripts/restore-test.sh

test-net: $(IMAGE)
	scripts/net-test.sh

test-net-rtl: $(IMAGE)
	NIC_DEVICE=rtl8139 scripts/net-test.sh

test-fwcfg:
	scripts/fwcfg-test.sh

initrd: $(INITRD)

clean:
	rm -rf $(BUILD) $(ARM64_BUILD) build-test build-fwcfg
