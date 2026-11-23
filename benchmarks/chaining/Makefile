# Micro-kernel de cadena productor-consumidor para la VPU. Ver README.md.
#
# Uso:
#   make help                    # esta ayuda
#   make                         # VARIANT=int, LMUL=1, DEPENDENT=1
#   make VARIANT=fp LMUL=8 DEPENDENT=0 ELEMENTS=2048
#   make VARIANT=war LMUL=4      # escritor con WAR (fase 3.3-B)
#   make check                   # desensamblado y perfil RVV
#   make clean
#
# Para compilar y simular en gem5 (offload y native), usa run.py:
#   python3 benchmarks/chaining/run.py --help

VARIANT ?= int
LMUL ?= 1
DEPENDENT ?= 1
ELEMENTS ?= 1024

CLANG ?= clang
OBJDUMP ?= llvm-objdump
PYTHON ?= python3
# No hay lld en todas las instalaciones; el ld de la toolchain GNU de
# RISC-V enlaza los objetos de Clang.
LINKER ?= $(firstword $(wildcard /opt/riscv/bin/riscv64-unknown-linux-gnu-ld) \
                      riscv64-linux-gnu-ld)

ifeq ($(VARIANT),int)
VARIANT_FLAGS = -DVARIANT_FP=0 -DVARIANT_MIXED=0
KERNEL_TYPES = vsetvli,vle32.v,vse32.v,vmul.vv,vadd.vv
else ifeq ($(VARIANT),fp)
VARIANT_FLAGS = -DVARIANT_FP=1 -DVARIANT_MIXED=0
KERNEL_TYPES = vsetvli,vle32.v,vse32.v,vfmul.vv,vfadd.vv
else ifeq ($(VARIANT),mixed)
VARIANT_FLAGS = -DVARIANT_FP=0 -DVARIANT_MIXED=1
KERNEL_TYPES = vsetvli,vle32.v,vse32.v,vfmul.vv,vadd.vv
else ifeq ($(VARIANT),war)
VARIANT_FLAGS = -DVARIANT_FP=0 -DVARIANT_MIXED=0 -DVARIANT_WAR=1
KERNEL_TYPES = vsetvli,vle32.v,vse32.v,vdiv.vv,vadd.vv,vfadd.vv
else
$(error VARIANT must be int, fp, mixed or war)
endif

ifeq ($(filter $(LMUL),1 4 8),)
$(error LMUL must be 1, 4 or 8)
endif
ifeq ($(filter $(DEPENDENT),0 1),)
$(error DEPENDENT must be 0 or 1)
endif

# Mismas opciones que concurrency. -ffp-contract=off evita que la
# referencia escalar fusione a * b + a en un fmadd.s.
TARGET_FLAGS = --target=riscv64-unknown-elf -march=rv64gcv -mabi=lp64d
BENCH_FLAGS = $(TARGET_FLAGS) -std=c11 -O2 \
              -fno-vectorize -fno-slp-vectorize -ffp-contract=off \
              -Wall -Wextra -Werror \
              -ffreestanding -fno-builtin -fno-stack-protector \
              -I../common
LINK_FLAGS = -nostdlib -static --ld-path=$(LINKER) -Wl,-e,_start

BUILD = build/$(VARIANT)-m$(LMUL)-d$(DEPENDENT)-n$(ELEMENTS)
BINARY = $(BUILD)/chaining
DISASM = $(BINARY).disasm

.PHONY: all help disasm check clean

all: $(BINARY)

$(BINARY): src/chaining.c ../common/vpu_runtime.h Makefile
	mkdir -p $(BUILD)
	$(CLANG) $(CPPFLAGS) $(CFLAGS) $(BENCH_FLAGS) \
	    -DELEMENTS=$(ELEMENTS) -DLMUL=$(LMUL) -DDEPENDENT=$(DEPENDENT) \
	    $(VARIANT_FLAGS) $< $(LDFLAGS) $(LINK_FLAGS) -o $@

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
