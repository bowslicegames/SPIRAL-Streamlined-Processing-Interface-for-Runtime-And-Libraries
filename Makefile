# Spiral - build system
#
#   make          build the bootable image (build/spiral.elf)
#   make run      boot it in QEMU with the serial console on stdio
#   make test     build with the self-test and run it headlessly
#   make clean    remove build output

CC      ?= gcc
LD      ?= ld
OBJCOPY ?= objcopy
PYTHON  ?= python3

BUILD   := build
CFLAGS  += -m64 -std=gnu11 -O2 -g \
           -ffreestanding -fno-builtin -fno-pic -fno-pie \
           -fno-stack-protector -fno-asynchronous-unwind-tables \
           -fno-unwind-tables -mgeneral-regs-only -mno-red-zone \
           -Wall -Wextra -Wno-unused-parameter -Wno-sign-compare \
           -I kernel/include $(CFLAGS_EXTRA)
ASFLAGS := -m64 -g

USER_CFLAGS := -m64 -O2 -g -ffreestanding -fno-builtin -nostdlib -static \
               -fno-pie -no-pie -fno-stack-protector \
               -fno-asynchronous-unwind-tables -mno-red-zone -Wall -Wextra

KSRCS   := $(sort $(wildcard kernel/*.c))
KOBJS   := $(patsubst kernel/%.c,$(BUILD)/%.o,$(KSRCS))

ROOT     := $(BUILD)/root
INITRD   := $(BUILD)/initrd.tar
INITROBJ := $(BUILD)/initrd.o
K64      := $(BUILD)/kernel64.elf
K64BIN   := $(BUILD)/kernel64.bin
K64OBJ   := $(BUILD)/kernel64_blob.o
IMAGE    := $(BUILD)/spiral.elf

OBJS64  := $(BUILD)/boot64.o $(BUILD)/isr.o $(KOBJS) $(INITROBJ)

STATIC_SRC := $(sort $(wildcard initrd/*/*))
STATIC_DST := $(patsubst initrd/%,$(ROOT)/%,$(STATIC_SRC))
USER_BINS  := $(ROOT)/bin/hello $(ROOT)/bin/fault \
              $(ROOT)/bin/hello.exe $(ROOT)/bin/hello.macho $(ROOT)/apps/hello.apk

.PHONY: all run test clean user initrd

all: $(IMAGE)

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

$(ROOT)/bin/hello.exe: tools/mkpe.py | $(BUILD)
	@mkdir -p $(ROOT)/bin
	$(PYTHON) tools/mkpe.py $@

$(ROOT)/bin/hello.macho: tools/mkmacho.py | $(BUILD)
	@mkdir -p $(ROOT)/bin
	$(PYTHON) tools/mkmacho.py $@

$(ROOT)/apps/hello.apk: tools/mkdex.py | $(BUILD)
	@mkdir -p $(ROOT)/apps
	$(PYTHON) tools/mkdex.py $@

$(ROOT)/%: initrd/% | $(BUILD)
	@mkdir -p $(dir $@)
	cp $< $@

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

# --- developer conveniences -------------------------------------------------

run: $(IMAGE)
	scripts/qemu.sh -kernel $(IMAGE) -display none -serial stdio \
		-no-reboot -m 256M -nic none

# Graphical window: uses whatever display backend this QEMU was built with.
# `make gui TOUCH=/tmp/spiral-touch.sock` attaches a COM2 touch digitizer.
gui: $(IMAGE)
	@if [ -n "$(TOUCH)" ]; then \
		scripts/qemu.sh -kernel $(IMAGE) -m 256M -nic none -no-reboot $(GUIARGS) \
			-chardev socket,id=touch,path=$(TOUCH),server=on,wait=off -serial chardev:touch; \
	else \
		scripts/qemu.sh -kernel $(IMAGE) -m 256M -nic none -no-reboot $(GUIARGS); \
	fi

test:
	scripts/test.sh

initrd: $(INITRD)

clean:
	rm -rf $(BUILD) build-test
