ROOT    := $(patsubst %/,%,$(dir $(abspath $(lastword $(MAKEFILE_LIST)))))
CC      := gcc
WERROR  ?= 0
CFLAGS  ?= -O2 -Wall -Wextra $(if $(filter 1,$(WERROR)),-Werror,)
BIN     := $(ROOT)/build/bin
QEMUBLD := $(ROOT)/build/qemu
INITRD  := $(ROOT)/build/vm/initramfs.cpio.gz
LIB     := $(ROOT)/libhddsim/hddsim.c
LIBDEPS := $(ROOT)/libhddsim/hddsim.c $(ROOT)/libhddsim/hddsim.h
BTL     := $(ROOT)/btl/btl.c
BTLDEPS := $(ROOT)/btl/btl.c $(ROOT)/btl/btl.h $(LIBDEPS)
NPROC   := $(shell nproc 2>/dev/null || echo 8)

.PHONY: all qemu-configure qemu test validate initramfs verify clean distclean help

all: $(BIN)/hddsim_ctl $(BIN)/replay_hc620_trace $(BIN)/hc620_btl $(BIN)/mini_dmzadm $(BIN)/paper_workloads $(BIN)/hddsim_selftest $(BIN)/btl_selftest $(BIN)/hddsim_validate ## Build utilities, BTL daemon, workloads, selftests, and validator

$(BIN):
	mkdir -p $@

$(BIN)/hddsim_ctl: $(ROOT)/tools/hddsim_ctl.c | $(BIN)
	$(CC) -static $(CFLAGS) -o $@ $<

$(BIN)/replay_hc620_trace: $(ROOT)/tools/replay_hc620_trace.c | $(BIN)
	$(CC) -static $(CFLAGS) -o $@ $<

$(BIN)/hc620_btl: $(ROOT)/tools/hc620_btl.c $(BTLDEPS) | $(BIN)
	$(CC) -static $(CFLAGS) -o $@ $< $(BTL) $(LIB) -luring -lpthread -lm

$(BIN)/mini_dmzadm: $(ROOT)/tools/mini_dmzadm.c | $(BIN)
	$(CC) -static $(CFLAGS) -o $@ $<

$(BIN)/paper_workloads: $(ROOT)/experiments/btl/paper_workloads.c | $(BIN)
	$(CC) -static $(CFLAGS) -o $@ $< -lpthread -lm

$(BIN)/hddsim_selftest: $(ROOT)/tests/hddsim_selftest.c $(LIBDEPS) | $(BIN)
	$(CC) -D_GNU_SOURCE $(CFLAGS) -g -fsanitize=address,undefined -o $@ $< $(LIB) -lm

$(BIN)/btl_selftest: $(ROOT)/tests/btl_selftest.c $(BTLDEPS) | $(BIN)
	$(CC) -D_GNU_SOURCE $(CFLAGS) -g -fsanitize=address,undefined -o $@ $< $(BTL) $(LIB) -lm

$(BIN)/hddsim_validate: $(ROOT)/tests/hddsim_validate.c $(LIBDEPS) | $(BIN)
	$(CC) -D_GNU_SOURCE $(CFLAGS) -o $@ $< $(LIB) -lm

test: $(BIN)/hddsim_selftest $(BIN)/btl_selftest ## Run ASan/UBSan model and BTL selftests (no VM needed)
	"$(BIN)/hddsim_selftest"
	"$(BIN)/btl_selftest"

validate: $(BIN)/hddsim_validate ## Run 250-cell offline validation (updates results/calibration/ & figure)
	cd "$(ROOT)" && "$(BIN)/hddsim_validate"
	python3 "$(ROOT)/tests/plot_offline_parity.py"

qemu-configure: ## Configure out-of-tree QEMU build in build/qemu for x86_64 KVM softmmu
	mkdir -p "$(QEMUBLD)"
	cd "$(QEMUBLD)" && PYTHONDONTWRITEBYTECODE=1 ../../qemu/configure --target-list=x86_64-softmmu --enable-kvm --disable-docs

qemu: ## Build qemu-system-x86_64 with scsi-hddsim and scsi-hddsim-fast
	@test -f "$(QEMUBLD)/build.ninja" || (echo "Error: build/qemu is not configured. Run 'make qemu-configure' or see docs/running.md." >&2; exit 1)
	ninja -C "$(QEMUBLD)" -j $(NPROC) qemu-system-x86_64

$(INITRD): $(BIN)/hddsim_ctl $(ROOT)/vm/build_initramfs.sh $(ROOT)/vm/guest/guest_init.sh
	"$(ROOT)/vm/build_initramfs.sh"

initramfs: $(INITRD) ## Build KVM guest initramfs in build/vm/initramfs.cpio.gz

verify: $(BIN)/hddsim_ctl qemu $(INITRD) ## Run live KVM ZBC & 3-way parity verification (requires /dev/kvm)
	"$(ROOT)/vm/verify_kvm.sh"

clean: ## Remove built utilities and verification scratch (keeps build/qemu & VM images)
	rm -rf "$(ROOT)/build/bin" "$(ROOT)/build/vm/verify" "$(ROOT)/build/vm/initrd_root"

distclean: ## Delete entire build/ directory (including build/qemu and VM disk images)
	rm -rf "$(ROOT)/build"

help: ## Show available make targets
	@grep -E '^[a-zA-Z_-]+:.*##' $(MAKEFILE_LIST) | awk 'BEGIN {FS = ":.*## "}; {printf "  %-16s %s\n", $$1, $$2}'
