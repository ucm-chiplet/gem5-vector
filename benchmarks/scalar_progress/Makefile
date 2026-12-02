# Progreso escalar con comandos vectoriales pendientes: trabajo escalar
# fuera (consecutive) o entre (interleaved) las instrucciones vectoriales.
#
# Uso:
#   make help                          # esta ayuda
#   make                               # VARIANT=consecutive, ELEMENTS=1024
#   make VARIANT=interleaved ELEMENTS=256
#   make check                         # desensamblado y perfil RVV
#   make clean
#
# Para compilar y simular en gem5 (offload y native), usa run.py:
#   python3 benchmarks/scalar_progress/run.py --help

VARIANT ?= consecutive
ELEMENTS ?= 1024

CLANG ?= clang
OBJDUMP ?= llvm-objdump
PYTHON ?= python3
# No hay lld en todas las instalaciones; el ld de la toolchain GNU de
# RISC-V enlaza los objetos de Clang.
LINKER ?= $(firstword $(wildcard /opt/riscv/bin/riscv64-unknown-linux-gnu-ld) \
                      riscv64-linux-gnu-ld)

# Tipos RVV exactos: check_profile.py exige que aparezcan todos, ninguno
# más y sólo dentro de runKernel.
KERNEL_TYPES = vsetvli,vle32.v,vse32.v,vdiv.vv,vadd.vx

ifeq ($(VARIANT),consecutive)
INTERLEAVED = 0
else ifeq ($(VARIANT),interleaved)
INTERLEAVED = 1
else
$(error VARIANT must be consecutive or interleaved)
endif

# Mismas opciones que Pathfinder: preparación y verificación escalares,
# ejecutable estático sin libc.
TARGET_FLAGS = --target=riscv64-unknown-elf -march=rv64gcv -mabi=lp64d
BENCH_FLAGS = $(TARGET_FLAGS) -std=c11 -O2 \
              -fno-vectorize -fno-slp-vectorize \
              -Wall -Wextra -Werror \
              -ffreestanding -fno-builtin -fno-stack-protector \
              -I../common
LINK_FLAGS = -nostdlib -static --ld-path=$(LINKER) -Wl,-e,_start

BUILD = build/$(VARIANT)-n$(ELEMENTS)
BINARY = $(BUILD)/scalar_progress
DISASM = $(BINARY).disasm

.PHONY: all help disasm check clean

all: $(BINARY)

help:
	@sed -n '1,/^$$/p' Makefile | sed 's/^# \{0,1\}//'

$(BINARY): src/scalar_progress.c ../common/vpu_runtime.h Makefile
	mkdir -p $(BUILD)
	$(CLANG) $(CPPFLAGS) $(CFLAGS) $(BENCH_FLAGS) \
	    -DELEMENTS=$(ELEMENTS) -DINTERLEAVED=$(INTERLEAVED) $< $(LDFLAGS) $(LINK_FLAGS) -o $@

$(DISASM): $(BINARY)
	$(OBJDUMP) -d --mattr=+v $< > $@

disasm: $(DISASM)

check: $(DISASM) ../common/check_profile.py
	$(PYTHON) ../common/check_profile.py --kernel runKernel \
	    --types $(KERNEL_TYPES) $<

clean:
	rm -rf build
