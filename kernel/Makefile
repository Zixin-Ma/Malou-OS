ARCH ?= riscv64
ifeq ($(ARCH),riscv64)
CROSS ?= riscv64-linux-gnu-
TARGET := kernel-rv
# Older RISC-V toolchains include CSR and fence.i in the base ISA and
# reject explicit extension names. Keep the kernel's C code integer-only.
RV_ISA := $(shell printf 'csrr t0, satp\nfence.i\n' | $(CROSS)gcc -x assembler -c \
          -march=rv64imac_zicsr_zifencei -mabi=lp64 -o /dev/null - >/dev/null 2>&1 \
          && echo rv64imac_zicsr_zifencei || echo rv64imac)
ARCH_FLAGS := -march=$(RV_ISA) -mabi=lp64 -mcmodel=medany
ifeq ($(RV_ISA),rv64imac)
# Old gas cannot enable D locally using .option arch, +d.
USER_AS_FLAGS := -march=rv64imafdc
endif
else ifeq ($(ARCH),loongarch64)
CROSS ?= loongarch64-linux-gnu-
TARGET := kernel-la
ARCH_FLAGS := -march=loongarch64 -mabi=lp64d -mstrict-align
else
$(error Unsupported ARCH=$(ARCH))
endif

CC := $(CROSS)gcc
ARCH_DIR := arch/$(ARCH)
BUILD := build/$(ARCH)
CFLAGS := $(ARCH_FLAGS) -O2 -g -Wall -Wextra -Werror -ffreestanding -fno-builtin -fno-stack-protector -fno-pie -fno-omit-frame-pointer -Iinclude -I$(ARCH_DIR)/include
CFLAGS += $(EXTRA_CFLAGS)
LDFLAGS := -nostdlib -static -no-pie -Wl,-T,$(ARCH_DIR)/linker.ld -Wl,--build-id=none

ifeq ($(ARCH),riscv64)
LTO ?= 1
ifeq ($(LTO),1)
CFLAGS += -flto=4
# Preserve the libc and integer helpers emitted after LTO internalization.
LDFLAGS += -Wl,-u,memcpy,-u,memset,-u,__clzdi2,-u,__ctzdi2
endif
endif

SOURCES := proc/init.c proc/group.c proc/exec.c proc/elf.c \
           syscall/core.c syscall/waitqueue.c syscall/fs.c syscall/proc.c syscall/signal.c syscall/net.c syscall/ipc.c syscall/table.c \
           syscall/anon.c syscall/mount_api.c syscall/fanotify.c syscall/inotify.c syscall/fasync.c syscall/io_ring.c syscall/userfault.c \
           mm/vm.c mm/slab.c mm/pagecache.c fs/ext4.c fs/fat.c fs/dcache.c fs/xattr.c fs/tmpfs.c fs/minix.c fs/ext2.c fs/loop.c fs/vfs.c \
           drivers/uart.c drivers/virtio_blk.c lib/string.c lib/log.c \
           $(ARCH_DIR)/platform.c $(ARCH_DIR)/trap.c $(ARCH_DIR)/mmu.c
ifeq ($(ARCH),loongarch64)
SOURCES += drivers/virtio_pci.c
endif
ifeq ($(MALOU_SHELL),1)
ifneq ($(ARCH),riscv64)
$(error The interactive console requires ARCH=riscv64)
endif
BUILD := build/riscv64-shell
TARGET := $(BUILD)/kernel-rv
CFLAGS += -DMALOU_SHELL
SOURCES += syscall/terminal.c
endif
ASSEMBLY := $(ARCH_DIR)/boot.S $(ARCH_DIR)/user.S
OBJECTS := $(patsubst %.c,$(BUILD)/%.o,$(SOURCES)) $(patsubst %.S,$(BUILD)/%.o,$(ASSEMBLY))

# Linux modules.builtin lists linked-in drivers under their conventional
# module names. Filter this architecture's actual objects, excluding VFS helpers.
BUILTINS := $(filter $(BUILD)/drivers/%.o $(BUILD)/fs/%.o,$(OBJECTS))
BUILTINS := $(filter-out $(BUILD)/fs/vfs.o $(BUILD)/fs/dcache.o $(BUILD)/fs/xattr.o,$(BUILTINS))
BUILTIN_NAMES := $(patsubst $(BUILD)/%.o,kernel/%.ko,$(BUILTINS))
CFLAGS += -I$(BUILD)

.PHONY: all clean FORCE
all: $(TARGET)

$(TARGET): $(OBJECTS) $(ARCH_DIR)/linker.ld
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ $(OBJECTS)

$(BUILD)/modules.builtin.inc: FORCE
	@mkdir -p $(@D)
	@printf '"%s\\n"\n' $(BUILTIN_NAMES) > $@.tmp
	@if cmp -s $@.tmp $@; then rm -f $@.tmp; else mv $@.tmp $@; fi

$(BUILD)/syscall/fs.o: $(BUILD)/modules.builtin.inc

$(BUILD)/compile-flags: FORCE
	@mkdir -p $(@D)
	@printf '%s\n' '$(CC)' '$(CFLAGS)' > $@.tmp
	@if cmp -s $@.tmp $@; then rm -f $@.tmp; else mv $@.tmp $@; fi

$(BUILD)/%.o: %.c Makefile $(BUILD)/compile-flags
	mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -MMD -MP -c -o $@ $<

$(BUILD)/%.o: %.S Makefile $(BUILD)/compile-flags
	mkdir -p $(dir $@)
	$(CC) $(CFLAGS) $(if $(filter arch/riscv64/user.S,$<),$(USER_AS_FLAGS)) -MMD -MP -c -o $@ $<

-include $(OBJECTS:.o=.d)

clean:
	rm -rf build kernel-rv kernel-la
