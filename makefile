SHELL := /bin/bash
.DEFAULT_GOAL := all

ASM := nasm
ASM_ELF_FLAGS := -f elf64 -P scripts/gnu-stack.nasm
ASM_BIN_FLAGS := -f bin
BUILD_DIR := build
ISO_DIR := iso
ISO_BOOT := $(ISO_DIR)/boot
GRUB_DIR := $(ISO_BOOT)/grub
KERNEL_SRC := kernel.asm
KERNEL_OBJ := $(BUILD_DIR)/kernel.o
KERNEL_ELF := $(BUILD_DIR)/axonos.elf
LINUX_IMAGE := $(BUILD_DIR)/axon
PAYLOAD_ELF := $(BUILD_DIR)/axonos.payload.elf
PAYLOAD_LZ4 := $(BUILD_DIR)/payload.lz4
PAYLOAD_BLOB_OBJ := $(BUILD_DIR)/payload_blob.o
PAYLOAD_LZ4_SYM := $(subst -,_,$(subst .,_,$(subst /,_,$(PAYLOAD_LZ4))))
KERNEL_BIN := $(BUILD_DIR)/kernel.bin
LINUX_STUB_SRC := linux_stub.asm
LINUX_STUB_OBJ := $(BUILD_DIR)/linux_stub.o
ISO_IMAGE := $(BUILD_DIR)/axonos.iso
STUB_SRC := boot/kzip_stub.c
STUB_OBJ := $(BUILD_DIR)/$(STUB_SRC:.c=.c.o)

# Linux-style kernel config (config.cfg → auto.conf + autoconf.h)
KCONFIG_FILE ?= $(BUILD_DIR)/.config
CONFIG_FILE ?= $(if $(wildcard $(KCONFIG_FILE)),$(KCONFIG_FILE),config.cfg)
CONFIG_FORMAT := $(if $(or $(filter $(KCONFIG_FILE),$(CONFIG_FILE)),$(filter .config,$(notdir $(CONFIG_FILE)))),--kconfig,)
GENCONFIG := scripts/genconfig.sh
AUTOCONF_DIR := $(BUILD_DIR)/include
AUTO_CONF := $(AUTOCONF_DIR)/config/auto.conf
AUTOCONF_H := $(AUTOCONF_DIR)/generated/autoconf.h


# Registration modules may retain native support code in the kernel.
config_enabled = $(filter y m,$(1))

CC := gcc -m64
# Optional: make CFLAGS_EXTRA='-DDEVEL_DEBUG=1' still works as an override.
CFLAGS_EXTRA ?=
OPTFLAGS ?= -g
CFLAGS := $(OPTFLAGS) -ffreestanding -nostdlib -fno-builtin -fno-stack-protector -fno-pic -mno-red-zone -mcmodel=kernel \
	-mgeneral-regs-only \
	-U_FORTIFY_SOURCE -D_FORTIFY_SOURCE=0 \
	-Wa,--noexecstack \
	-Iinc -I$(AUTOCONF_DIR) -include kconfig.h -MMD -MP $(CFLAGS_EXTRA)
LDFLAGS := -m elf_x86_64 -z noexecstack

# ld -b binary objects lack .note.GNU-stack; add it with objcopy (quiet, no ld warn).
define mark_noexecstack
	@: > $(BUILD_DIR)/.empty_note
	@objcopy --add-section .note.GNU-stack=$(BUILD_DIR)/.empty_note \
		--set-section-flags .note.GNU-stack=contents,readonly $(1)
endef

SOURCE_DIRS := boot core cpu crypto drv fs libc mem mm net syscall
CSRCS := $(shell find $(SOURCE_DIRS) -path 'core/nss_dns_shim' -prune -o -path 'core/nss_files_shim' -prune -o -type f -name '*.c' -print | sort)
COBJS := $(patsubst %.c,$(BUILD_DIR)/%.c.o,$(CSRCS))
DEPS := $(COBJS:.o=.d)

ASMSRCS := $(shell find $(SOURCE_DIRS) -type f -name '*.asm' -print | sort)
ASMOBJS := $(patsubst %.asm,$(BUILD_DIR)/%.asm.o,$(ASMSRCS))

# GAS (preprocessed) assembly sources
SSRCS := $(shell find $(SOURCE_DIRS) -type f -name '*.S' -print | sort)
SOBJS := $(patsubst %.S,$(BUILD_DIR)/%.S.o,$(SSRCS))

LINUX_STUB_SRC := $(filter %/linux_stub.asm,$(ASMSRCS))
LINUX_STUB_OBJ := $(if $(LINUX_STUB_SRC),$(BUILD_DIR)/$(LINUX_STUB_SRC:.asm=.asm.o),)
OTHER_ASM_OBJS := $(filter-out $(LINUX_STUB_OBJ) $(BUILD_DIR)/cpu/smp/ap_trampoline.asm.o,$(ASMOBJS))
PAYLOAD_COBJS := $(filter-out $(STUB_OBJ),$(COBJS))

AP_TRAMP_BIN := $(BUILD_DIR)/ap_trampoline.bin
AP_TRAMP_OBJ := $(BUILD_DIR)/ap_trampoline.bin.o
AP_TRAMP_BIN_SYM := $(subst -,_,$(subst .,_,$(subst /,_,$(AP_TRAMP_BIN))))

# Host-built glibc NSS shims; embedded into payload.
# Use a short path for ld -b binary so _binary_* symbols stay predictable; then
# rename via nm-discovered names (handles absolute $< paths / different linkers).
NSS_DNS_SHIM := $(BUILD_DIR)/nss_dns/shim
NSS_DNS_BLOB_OBJ := $(BUILD_DIR)/nss_dns/shim_blob.o
NSS_FILES_SHIM := $(BUILD_DIR)/nss_files/shim
NSS_FILES_BLOB_OBJ := $(BUILD_DIR)/nss_files/shim_blob.o
ASCII_PF2 := $(BUILD_DIR)/fonts/ascii.pf2
ASCII_PF2_BLOB_OBJ := $(BUILD_DIR)/fonts/ascii_pf2_blob.o
ASCII_PF2_SRC := $(firstword $(wildcard /usr/share/grub/ascii.pf2 /boot/grub/fonts/ascii.pf2))
SYS_CA_PEM := $(BUILD_DIR)/certs/axonos-system-ca.pem
SYS_CA_BLOB_OBJ := $(BUILD_DIR)/certs/axonos-system-ca.blob.o

.PHONY: all kernel iso initrd glibc-iso autofs4-module clean run run-serial run-uefi for-production config menuconfig olddefconfig oldconfig archive test test-build test-boot FORCE

all: iso

# Regenerate autoconf when config.cfg changes (or on `make config`).
$(AUTO_CONF) $(AUTOCONF_H) &: $(CONFIG_FILE) $(GENCONFIG) scripts/genconfig.py FORCE
	@bash $(GENCONFIG) $(CONFIG_FORMAT) $(CONFIG_FILE) $(AUTOCONF_DIR)

FORCE:

# Rebuild when compiler/options change, not only when sources change.
BUILD_FLAGS := $(BUILD_DIR)/build.flags
$(BUILD_FLAGS): FORCE
	@mkdir -p $(dir $@)
	@printf '%s\n' '$(CC)' '$(CFLAGS)' '$(ASM)' '$(ASM_ELF_FLAGS)' '$(LDFLAGS)' > $@.tmp
	@cmp -s $@.tmp $@ && rm -f $@.tmp || mv -f $@.tmp $@

$(COBJS) $(SOBJS) $(ASMOBJS): $(BUILD_FLAGS)

config: $(AUTO_CONF)
	@echo "Active config: $(CONFIG_FILE)"
	@echo "  auto.conf:  $(AUTO_CONF)"
	@echo "  autoconf.h: $(AUTOCONF_H)"

# Linux's host-only Kconfig frontends use their original GPL-2.0 license;
# see third_party/kconfig/README.axonos. They are not linked into AxonOS.
HOSTCC ?= cc
KCONFIG_SRC := third_party/kconfig/kconfig
KCONFIG_INCLUDE := third_party/kconfig/include
KCONFIG_HOST_DIR := $(BUILD_DIR)/host-kconfig
KCONFIG_COMMON := $(addprefix $(KCONFIG_SRC)/,confdata.c expr.c lexer.lex.c menu.c parser.tab.c preprocess.c symbol.c util.c)
KCONFIG_HEADERS := $(wildcard $(KCONFIG_SRC)/*.h $(KCONFIG_SRC)/lxdialog/*.h $(KCONFIG_INCLUDE)/*.h)
KCONFIG_DIALOG := $(addprefix $(KCONFIG_SRC)/lxdialog/,checklist.c inputbox.c menubox.c textbox.c util.c yesno.c)

$(KCONFIG_HOST_DIR)/conf: $(KCONFIG_SRC)/conf.c $(KCONFIG_COMMON) $(KCONFIG_HEADERS)
	@mkdir -p $(dir $@)
	@$(HOSTCC) -O2 -I$(KCONFIG_SRC) -I$(KCONFIG_INCLUDE) $(KCONFIG_SRC)/conf.c $(KCONFIG_COMMON) -o $@

$(KCONFIG_HOST_DIR)/mconf: $(KCONFIG_SRC)/mconf.c $(KCONFIG_SRC)/mnconf-common.c $(KCONFIG_COMMON) $(KCONFIG_DIALOG) $(KCONFIG_HEADERS)
	@mkdir -p $(dir $@)
	@$(HOSTCC) -O2 -I$(KCONFIG_SRC) -I$(KCONFIG_INCLUDE) $$(pkg-config --cflags ncursesw 2>/dev/null || true) $(KCONFIG_SRC)/mconf.c $(KCONFIG_SRC)/mnconf-common.c $(KCONFIG_COMMON) $(KCONFIG_DIALOG) -o $@ $$(pkg-config --libs ncursesw 2>/dev/null || printf '%s' '-lncursesw')

# Import legacy settings only when this build directory has no .config.
menuconfig: $(KCONFIG_HOST_DIR)/conf $(KCONFIG_HOST_DIR)/mconf
	@python3 scripts/kconfig.py $@ "$(KCONFIG_FILE)" "$(CONFIG_FILE)" "$(KCONFIG_HOST_DIR)/conf" "$(KCONFIG_HOST_DIR)/mconf"

olddefconfig: $(KCONFIG_HOST_DIR)/conf
	@python3 scripts/kconfig.py $@ "$(KCONFIG_FILE)" "$(CONFIG_FILE)" "$(KCONFIG_HOST_DIR)/conf" "$(KCONFIG_HOST_DIR)/mconf"

for-production:
	@$(MAKE) CONFIG_FILE=config.production.cfg OPTFLAGS='-O0 -g0' iso

kernel: $(LINUX_IMAGE)
	@if grep -qx 'AUTOFS_FS=m' "$(AUTO_CONF)"; then \
		$(MAKE) autofs4-module BUILD_DIR="$(BUILD_DIR)" CONFIG_FILE="$(CONFIG_FILE)"; \
	fi

autofs4-module: $(BUILD_DIR)/modules/autofs4.ko

$(BUILD_DIR)/modules/autofs4.ko: tools/autofs-test/build-core-module.sh \
        tools/autofs-test/autofs4-module.c tools/autofs-test/autofs4-module.S \
        fs/virt/autofs.c fs/virt/autofs_proto.c fs/virt/autofs_options.c \
        fs/virt/autofs_ioctl.c inc/autofs.h inc/autofs_proto.h inc/autofs_options.h \
        inc/autofs_ioctl.h
	@mkdir -p "$(dir $@)"
	@work=$$(mktemp -d "$(dir $@)/.autofs-build.XXXXXX"); \
	trap 'rm -rf "$$work"' EXIT; \
	bash tools/autofs-test/build-core-module.sh "$$work/autofs4.ko" autofs4 && \
	mv -f "$$work/autofs4.ko" "$@"

$(BUILD_DIR)/%.asm.o: %.asm
	@mkdir -p $(dir $@)
	@echo "NASM		$<"
	@$(ASM) $(ASM_ELF_FLAGS) -o $@ $<

$(BUILD_DIR)/crypto/%.c.o: crypto/%.c $(AUTOCONF_H)
	@mkdir -p $(dir $@)
	@echo "CC [O2]		$<"
	@$(CC) $(CFLAGS) -O2 -c -o $@ $<

$(BUILD_DIR)/syscall/dispatch/syscall_dispatch.c.o: syscall/dispatch/syscall_dispatch.c $(AUTOCONF_H)
	@mkdir -p $(dir $@)
	@echo "CC [O2]		$<"
	@$(CC) $(CFLAGS) -O2 -c -o $@ $<

# These mostly setup and reporting paths must fit below the fixed 4 MiB
# userspace ET_EXEC boundary. Keep hot I/O and memory-management paths at their
# existing optimization levels; retain the linker assertion as the final check.
SIZE_OPTIMIZED_SRCS := core/entry/init.c cpu/etc/sysinfo.c \
	fs/virt/procfs.c fs/virt/sysfs.c drv/video/vga.c
SIZE_OPTIMIZED_OBJS := $(patsubst %.c,$(BUILD_DIR)/%.c.o,$(SIZE_OPTIMIZED_SRCS))
$(SIZE_OPTIMIZED_OBJS): $(BUILD_DIR)/%.c.o: %.c $(AUTOCONF_H) makefile
	@mkdir -p $(dir $@)
	@echo "CC [Os]		$<"
	@$(CC) $(CFLAGS) -Os -c -o $@ $<

# Cold DSO faults run both the VMA lookup and the gzip decoder.
LOADER_HOT_OBJS := $(BUILD_DIR)/fs/virt/zlib_inflate.c.o $(BUILD_DIR)/mm/user_vma.c.o
$(LOADER_HOT_OBJS): $(BUILD_DIR)/%.c.o: %.c $(AUTOCONF_H) makefile
	@mkdir -p $(dir $@)
	@echo "CC [O2]		$<"
	@$(CC) $(CFLAGS) -O2 -c -o $@ $<

$(BUILD_DIR)/%.c.o: %.c $(AUTOCONF_H)
	@mkdir -p $(dir $@)
	@echo "CC		$<"
	@$(CC) $(CFLAGS) -c -o $@ $<

-include $(DEPS)

# Build rule for GAS .S files (with C preprocessor)
$(BUILD_DIR)/%.S.o: %.S $(AUTOCONF_H)
	@mkdir -p $(dir $@)
	@echo "CC		$<"
	@$(CC) $(CFLAGS) -c -o $@ $<

$(AP_TRAMP_BIN): cpu/smp/ap_trampoline.asm
	@mkdir -p $(dir $@)
	@echo "NASM(BIN)	$<"
	@$(ASM) $(ASM_BIN_FLAGS) -o $@ $<

$(AP_TRAMP_OBJ): $(AP_TRAMP_BIN)
	@echo "LD(BIN)	$<"
	@ld -r -b binary -o $@ $<
	@objcopy \
		--redefine-sym _binary_$(AP_TRAMP_BIN_SYM)_start=ap_trampoline_bin_start \
		--redefine-sym _binary_$(AP_TRAMP_BIN_SYM)_end=ap_trampoline_bin_end \
		"$@"
	@$(call mark_noexecstack,$@)

# nostdlib — must not NEEDED libc.so.6 (static busybox dlopen), same as files shim.
$(NSS_DNS_SHIM): core/nss_dns_shim/nss_dns.c
	@mkdir -p $(dir $@)
	@echo "HOST CC [nss_dns]	$<"
	@gcc -shared -fPIC -O2 -nostdlib -nodefaultlibs -fno-builtin -ffreestanding \
		-fno-tree-loop-distribute-patterns \
		-Wall -Wextra -Wl,-soname,libnss_dns.so.2 -Wl,--no-undefined -o $@ $<

$(NSS_DNS_BLOB_OBJ): $(NSS_DNS_SHIM)
	@echo "LD(BIN) [nss_dns]	$<"
	@ld -r -b binary -o $@.tmp $< && \
	START=$$(nm $@.tmp | awk '$$3 ~ /^_binary_.*_start$$/ {print $$3; exit}') && \
	END=$$(nm $@.tmp | awk '$$3 ~ /^_binary_.*_end$$/ {print $$3; exit}') && \
	test -n "$$START" && test -n "$$END" && \
	objcopy --redefine-sym $$START=nss_dns_so_blob_start --redefine-sym $$END=nss_dns_so_blob_end $@.tmp $@ && \
	rm -f $@.tmp
	@$(call mark_noexecstack,$@)

# nostdlib — must not NEEDED libc.so.6 (static busybox dlopen).
$(NSS_FILES_SHIM): core/nss_files_shim/nss_files.c
	@mkdir -p $(dir $@)
	@echo "HOST CC [nss_files]	$<"
	@gcc -shared -fPIC -O2 -nostdlib -nodefaultlibs -fno-builtin -ffreestanding \
		-fno-tree-loop-distribute-patterns \
		-Wall -Wextra -Wl,-soname,libnss_files.so.2 -Wl,--no-undefined -o $@ $<

$(NSS_FILES_BLOB_OBJ): $(NSS_FILES_SHIM)
	@echo "LD(BIN) [nss_files]	$<"
	@ld -r -b binary -o $@.tmp $< && \
	START=$$(nm $@.tmp | awk '$$3 ~ /^_binary_.*_start$$/ {print $$3; exit}') && \
	END=$$(nm $@.tmp | awk '$$3 ~ /^_binary_.*_end$$/ {print $$3; exit}') && \
	test -n "$$START" && test -n "$$END" && \
	objcopy --redefine-sym $$START=nss_files_so_blob_start --redefine-sym $$END=nss_files_so_blob_end $@.tmp $@ && \
	rm -f $@.tmp
	@$(call mark_noexecstack,$@)

$(SYS_CA_PEM):
	@mkdir -p $(dir $@)
	@if command -v openssl >/dev/null 2>&1; then \
		echo "OPENSSL	$@"; \
		openssl req -x509 -newkey ec -pkeyopt ec_paramgen_curve:prime256v1 \
			-keyout $(BUILD_DIR)/certs/axonos-system-ca.key -nodes \
			-subj "/C=RU/CN=AxonOS System CA" -days 3650 -out $@ >/dev/null 2>&1 \
			|| { echo "warning: openssl req failed — empty system CA" >&2; printf '' > $@; }; \
	else \
		echo "warning: openssl missing — empty system CA" >&2; \
		printf '' > $@; \
	fi

$(SYS_CA_BLOB_OBJ): $(SYS_CA_PEM)
	@echo "LD(BIN) [system_ca]	$<"
	@ld -r -b binary -o $@.tmp $< && \
	START=$$(nm $@.tmp | awk '$$3 ~ /^_binary_.*_start$$/ {print $$3; exit}') && \
	END=$$(nm $@.tmp | awk '$$3 ~ /^_binary_.*_end$$/ {print $$3; exit}') && \
	test -n "$$START" && test -n "$$END" && \
	objcopy --redefine-sym $$START=axonos_system_ca_pem_start --redefine-sym $$END=axonos_system_ca_pem_end $@.tmp $@ && \
	rm -f $@.tmp
	@$(call mark_noexecstack,$@)

$(ASCII_PF2):
	@mkdir -p $(dir $@)
	@if [ -n "$(ASCII_PF2_SRC)" ] && [ -f "$(ASCII_PF2_SRC)" ]; then \
		cp "$(ASCII_PF2_SRC)" $@; \
	else \
		echo "warning: no host ascii.pf2 — font blob empty" >&2; \
		printf '' > $@; \
	fi

$(ASCII_PF2_BLOB_OBJ): $(ASCII_PF2)
	@echo "LD(BIN) [ascii.pf2]	$<"
	@ld -r -b binary -o $@.tmp $< && \
	START=$$(nm $@.tmp | awk '$$3 ~ /^_binary_.*_start$$/ {print $$3; exit}') && \
	END=$$(nm $@.tmp | awk '$$3 ~ /^_binary_.*_end$$/ {print $$3; exit}') && \
	test -n "$$START" && test -n "$$END" && \
	objcopy --redefine-sym $$START=ascii_pf2_blob_start --redefine-sym $$END=ascii_pf2_blob_end $@.tmp $@ && \
	rm -f $@.tmp
	@$(call mark_noexecstack,$@)

$(PAYLOAD_ELF): $(OTHER_ASM_OBJS) $(SOBJS) $(AP_TRAMP_OBJ) $(NSS_DNS_BLOB_OBJ) $(NSS_FILES_BLOB_OBJ) $(SYS_CA_BLOB_OBJ) $(ASCII_PF2_BLOB_OBJ) $(PAYLOAD_COBJS) linker.payload.ld
	@mkdir -p $(BUILD_DIR)
	@echo "LD		$@"
	@ld $(LDFLAGS) -T linker.payload.ld -o $@ $(filter %.o,$^)

$(PAYLOAD_LZ4): $(PAYLOAD_ELF)
	@echo "LZ4		$<"
	@lz4 -z -f --content-size "$<" "$@" >/dev/null

$(PAYLOAD_BLOB_OBJ): $(PAYLOAD_LZ4)
	@echo "LD(BIN)		$<"
	@ld -r -b binary -o "$@" "$<"
	@objcopy \
		--redefine-sym _binary_$(PAYLOAD_LZ4_SYM)_start=_binary_build_payload_lz4_start \
		--redefine-sym _binary_$(PAYLOAD_LZ4_SYM)_end=_binary_build_payload_lz4_end \
		--redefine-sym _binary_$(PAYLOAD_LZ4_SYM)_size=_binary_build_payload_lz4_size \
		"$@"
	@$(call mark_noexecstack,$@)

$(KERNEL_ELF): $(LINUX_STUB_OBJ) $(STUB_OBJ) $(BUILD_DIR)/mem/bootmem.c.o $(PAYLOAD_BLOB_OBJ) linker.stub.ld
	@mkdir -p $(BUILD_DIR)
	@echo "LD		$@"
	@ld $(LDFLAGS) -T linker.stub.ld -o $@ $(filter %.o,$^)

$(KERNEL_BIN): $(KERNEL_ELF)
	@objcopy -O binary $< $@

$(LINUX_IMAGE): $(KERNEL_ELF) tools/linux-boot-lab/build-image.py
	@mkdir -p $(BUILD_DIR)
	@tmp="$@.tmp"; rm -f "$$tmp"; \
	python3 tools/linux-boot-lab/build-image.py --build-dir "$(BUILD_DIR)" "$$tmp" && \
	mv -f "$$tmp" "$@"

$(GRUB_DIR)/grub.cfg: | $(GRUB_DIR)
	@echo "Missing $@: restore the tracked GRUB configuration" >&2
	@exit 1

$(GRUB_DIR):
	@mkdir -p $(GRUB_DIR)




# ISO packaging never rebuilds the existing initrd.
iso: kernel
	@python3 tools/assemble-iso.py "$(ISO_DIR)" "$(LINUX_IMAGE)" "$(ISO_IMAGE)"

# The first run populates INITRD_ROOT from the existing archive; later runs
# pack that directory, so edits persist and are never silently discarded.
INITRD_ROOT ?= $(BUILD_DIR)/initrd-root
initrd:
	@tools/build-initrd.sh "$(ISO_BOOT)/initfs.sfs" "$(INITRD_ROOT)"

glibc-iso: iso

QEMU_MEMORY ?= 3072M
QEMU_SMP ?= 4
# Override with `make run-uefi QEMU_ACCEL=` to use QEMU's TCG fallback.
QEMU_ACCEL ?= -enable-kvm -cpu host

run: archive iso
	@qemu-system-x86_64 -cdrom $(ISO_IMAGE) -m $(QEMU_MEMORY) -smp $(QEMU_SMP) $(QEMU_ACCEL) -serial stdio -boot d -drive file=../disk.img,format=raw -device e1000,netdev=net0 -netdev user,id=net0,hostfwd=tcp::2222-:22 -vga vmware

# Output-only serial console; intentionally attach no host disks or network.
run-serial:
	@test -f "$(ISO_IMAGE)" || { echo "run-serial: missing $(ISO_IMAGE)" >&2; exit 1; }
	@qemu-system-x86_64 -cdrom "$(ISO_IMAGE)" -m $(QEMU_MEMORY) -smp $(QEMU_SMP) $(QEMU_ACCEL) -boot d -display none -serial stdio -monitor none -nic none -no-reboot

# UEFI (OVMF). Support Debian's ovmf and Gentoo's edk2-bin layouts.
OVMF_CODE ?= $(firstword $(wildcard \
	/usr/share/OVMF/OVMF_CODE_4M.fd \
	/usr/share/edk2/OvmfX64/OVMF_CODE_4M.fd \
	/usr/share/edk2/ovmf/OVMF_CODE_4M.fd \
	/usr/share/edk2/OvmfX64/OVMF_CODE.fd \
	/usr/share/ovmf/OVMF.fd \
	/usr/share/qemu/OVMF.fd))
OVMF_VARS_SRC ?= $(firstword $(wildcard \
	/usr/share/OVMF/OVMF_VARS_4M.fd \
	/usr/share/edk2/OvmfX64/OVMF_VARS_4M.fd \
	/usr/share/edk2/ovmf/OVMF_VARS_4M.fd \
	/usr/share/edk2/OvmfX64/OVMF_VARS.fd))
OVMF_VARS := $(BUILD_DIR)/OVMF_VARS.fd

run-uefi: archive iso
	@test -n "$(OVMF_CODE)" || { echo "run-uefi: OVMF firmware not found (Debian: ovmf; Gentoo: sys-firmware/edk2-bin)" >&2; exit 1; }
	@test -d /usr/lib/grub/x86_64-efi || { \
		echo "run-uefi: GRUB EFI modules missing; on Gentoo set GRUB_PLATFORMS=\"pc efi-64\" in /etc/portage/make.conf, then emerge --ask --changed-use sys-boot/grub sys-fs/mtools and rerun make run-uefi" >&2; \
		exit 1; \
	}
	@mkdir -p $(BUILD_DIR)
	@if [ -n "$(OVMF_VARS_SRC)" ]; then \
		cp -f "$(OVMF_VARS_SRC)" "$(OVMF_VARS)"; \
		qemu-system-x86_64 \
			-drive if=pflash,format=raw,readonly=on,file="$(OVMF_CODE)" \
			-drive if=pflash,format=raw,file="$(OVMF_VARS)" \
			-cdrom $(ISO_IMAGE) -m $(QEMU_MEMORY) -smp $(QEMU_SMP) $(QEMU_ACCEL) -serial stdio -boot d \
			-drive file=../disk.img,format=raw -device e1000,netdev=net0 -netdev user,id=net0 \
			-vga vmware; \
	else \
		qemu-system-x86_64 -bios "$(OVMF_CODE)" \
			-cdrom $(ISO_IMAGE) -m $(QEMU_MEMORY) -smp $(QEMU_SMP) $(QEMU_ACCEL) -serial stdio -boot d \
			-drive file=../disk.img,format=raw -device e1000,netdev=net0 -netdev user,id=net0 \
			-vga vmware; \
	fi

test-boot:
	@tools/headless-openrc-boot.sh

test-build:
	@python3 tools/test-build.py

test: test-build
	@set -e; for test in tools/test-*.py; do \
		[ "$$test" = tools/test-build.py ] || python3 "$$test"; \
	done

# Run with bridged networking (real IP from router) - requires sudo and br0 bridge
run-bridge: iso
	@echo "Note: Requires bridge 'br0' to be configured. Run with sudo."
	@qemu-system-x86_64 -cdrom $(ISO_IMAGE) -m $(QEMU_MEMORY) -serial stdio -boot d -hda ../disk.img \
		-device e1000,netdev=net0 -netdev bridge,id=net0,br=br0

# Run with TAP networking (real IP from router) - requires sudo
run-tap: iso
	@echo "Creating TAP interface... (requires sudo)"
	@sudo ip tuntap add dev tap0 mode tap user $(USER) 2>/dev/null || true
	@sudo ip link set tap0 up 2>/dev/null || true
	@sudo ip link set tap0 master br0 2>/dev/null || echo "Warning: br0 not found, tap0 not bridged"
	@qemu-system-x86_64 -cdrom $(ISO_IMAGE) -m $(QEMU_MEMORY) -serial stdio -boot d -hda ../disk.img \
		-device e1000,netdev=net0 -netdev tap,id=net0,ifname=tap0,script=no,downscript=no

debug: iso
	@qemu-system-x86_64 -cdrom $(ISO_IMAGE) -m 1024M -smp 2 -serial stdio -hda ../disk.img -boot d -s -S & gdb -ex "target remote localhost:1234" $(PAYLOAD_ELF)

disk:
	@truncate -s 1G ../disk.img
	@echo "Created 1GiB blank ../disk.img (partition with fdisk from the live CD)"

# Host helper for converting a legacy initfs.cpio into SquashFS.
MKINITFS_SQUASH := tools/mkinitfs-squashfs.sh
INJECT_APT_LIBS := tools/inject-apt-libs.sh
POPULATE_APT_ROOTFS := tools/populate-apt-rootfs.sh
INJECT_APT_ROOTFS := tools/inject-apt-rootfs.sh

archive:
	@mkdir -p $(BUILD_DIR) $(ISO_BOOT)
	@if [ ! -f iso/boot/initfs.sfs ]; then \
		if [ -f initfs.sfs ]; then \
			cp -f initfs.sfs iso/boot/initfs.sfs; \
		elif [ -f initfs.cpio ]; then \
			$(MKINITFS_SQUASH) initfs.cpio iso/boot/initfs.sfs; \
		elif [ -f iso/boot/initfs.cpio ]; then \
			$(MKINITFS_SQUASH) iso/boot/initfs.cpio iso/boot/initfs.sfs; \
		else \
			echo "Missing initfs: supply a trusted initfs.sfs or initfs.cpio locally" >&2; \
			exit 1; \
		fi; \
	fi
	@test -f iso/boot/initfs.sfs

# Host Debian apt's .so closure → iso/boot/initfs.sfs (/lib/x86_64-linux-gnu).
initfs-apt-libs: archive
	@$(INJECT_APT_LIBS) iso/boot/initfs.sfs

# GNU dpkg + apt methods + Debian sources → $HOME/rootfs and initfs.sfs.
initfs-apt: archive
	@$(POPULATE_APT_ROOTFS) $(HOME)/rootfs
	@$(INJECT_APT_ROOTFS) iso/boot/initfs.sfs

clean:
	@rm -rf $(BUILD_DIR)

# Show resolved options from the active config file.
oldconfig: config
	@grep -vE '^(# Generated|# m is|$)' $(AUTO_CONF) || true
