# Micro-kernel de multiplicación-acumulación (vmacc, vfmacc). Ver README.md.
#
# Uso:
#   make help                    # esta ayuda
#   make                         # ELEMENTS=64
#   make ELEMENTS=256
#   make check                   # desensamblado y perfil RVV
#   make clean
#
# Para compilar y simular en gem5 (offload y native), usa run.py:
#   python3 benchmarks/macc/run.py --help

ELEMENTS ?= 64

CLANG ?= clang
OBJDUMP ?= llvm-objdump
PYTHON ?= python3
# No hay lld en todas las instalaciones; el ld de la toolchain GNU de
# RISC-V enlaza los objetos de Clang.
LINKER ?= $(firstword $(wildcard /opt/riscv/bin/riscv64-unknown-linux-gnu-ld) \
                      riscv64-linux-gnu-ld)

MEMORY_TYPES = vle8.v,vle16.v,vle32.v,vle64.v,vse8.v,vse16.v,vse32.v,vse64.v
ARITHMETIC_TYPES = vmacc.vv,vmacc.vx,vfmacc.vv,vfmacc.vf,vmul.vv
KERNEL_TYPES = vsetvli,$(MEMORY_TYPES),$(ARITHMETIC_TYPES)

# Mismas opciones que concurrency. -ffp-contract=off deja la única
# multiplicación-suma fusionada de la referencia en el fmadd.s explícito.
TARGET_FLAGS = --target=riscv64-unknown-elf -march=rv64gcv -mabi=lp64d
BENCH_FLAGS = $(TARGET_FLAGS) -std=c11 -O2 \
              -fno-vectorize -fno-slp-vectorize -ffp-contract=off \
              -Wall -Wextra -Werror \
              -ffreestanding -fno-builtin -fno-stack-protector \
              -I../common
LINK_FLAGS = -nostdlib -static --ld-path=$(LINKER) -Wl,-e,_start

BUILD = build/n$(ELEMENTS)
BINARY = $(BUILD)/macc
DISASM = $(BINARY).disasm

.PHONY: all help disasm check clean

all: $(BINARY)

$(BINARY): src/macc.c ../common/vpu_runtime.h Makefile
	mkdir -p $(BUILD)
	$(CLANG) $(CPPFLAGS) $(CFLAGS) $(BENCH_FLAGS) \
	    -DELEMENTS=$(ELEMENTS) $< $(LDFLAGS) $(LINK_FLAGS) -o $@

$(DISASM): $(BINARY)
	$(OBJDUMP) -d --mattr=+v $< > $@

disasm: $(DISASM)

check: $(DISASM) ../common/check_profile.py
	$(PYTHON) ../common/check_profile.py --kernel runKernel \
	    --types $(KERNEL_TYPES) $<

help:
	@sed -n '1,/^$$/p' Makefile | sed 's/^# \{0,1\}//'

clean:
	rm -rf build
