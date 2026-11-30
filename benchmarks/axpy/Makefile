# AXPY (RiVEC) para la VPU: benchmark de cierre del hito 3. Ver README.md.
#
# Uso:
#   make help                    # esta ayuda
#   make                         # ELEMENTS=1024, PATTERN=ara
#   make ELEMENTS=4096 PATTERN=ramp
#   make check                   # desensamblado y perfil RVV
#   make clean
#
# Para compilar y simular en gem5 (offload y native), usa run.py:
#   python3 benchmarks/axpy/run.py --help

ELEMENTS ?= 1024
# ara: datos constantes de RiVEC; ramp: distintos por elemento.
PATTERN ?= ara

CLANG ?= clang
OBJDUMP ?= llvm-objdump
PYTHON ?= python3
# No hay lld en todas las instalaciones; el ld de la toolchain GNU de
# RISC-V enlaza los objetos de Clang.
LINKER ?= $(firstword $(wildcard /opt/riscv/bin/riscv64-unknown-linux-gnu-ld) \
                      riscv64-linux-gnu-ld)

ifeq ($(PATTERN),ara)
PATTERN_FLAG = -DPATTERN=PATTERN_ARA
else ifeq ($(PATTERN),ramp)
PATTERN_FLAG = -DPATTERN=PATTERN_RAMP
else
$(error PATTERN debe ser ara o ramp)
endif

# Opciones acordadas para los benchmarks de cierre: -O2 -fno-vectorize
# -fno-slp-vectorize dejan escalares la inicialización y la verificación.
# El resto construye un ejecutable estático sin libc, como Pathfinder.
# gnu11, y no c11, porque el kernel de RiVEC usa la palabra clave asm.
TARGET_FLAGS = --target=riscv64-unknown-elf -march=rv64gcv -mabi=lp64d
BENCH_FLAGS = $(TARGET_FLAGS) -std=gnu11 -O2 \
              -fno-vectorize -fno-slp-vectorize \
              -Wall -Wextra -Werror \
              -ffreestanding -fno-builtin -fno-stack-protector \
              -I../common -Isrc
LINK_FLAGS = -nostdlib -static --ld-path=$(LINKER) -Wl,-e,_start

BUILD = build/$(PATTERN)-n$(ELEMENTS)
BINARY = $(BUILD)/axpy
DISASM = $(BINARY).disasm
SOURCES = src/kernel.c src/main.c

.PHONY: all help disasm check clean

all: $(BINARY)

$(BINARY): $(SOURCES) src/axpy.h ../common/vpu_runtime.h Makefile
	mkdir -p $(BUILD)
	$(CLANG) $(CPPFLAGS) $(CFLAGS) $(BENCH_FLAGS) $(PATTERN_FLAG) \
	    -DELEMENTS=$(ELEMENTS) $(SOURCES) $(LDFLAGS) $(LINK_FLAGS) -o $@

$(DISASM): $(BINARY)
	$(OBJDUMP) -d --mattr=+v $< > $@

disasm: $(DISASM)

# Los 4 tipos RVV del kernel de AXPY (plan de benchmarks).
KERNEL_TYPES = vsetvli,vle64.v,vse64.v,vfmacc.vf

check: $(DISASM) ../common/check_profile.py
	$(PYTHON) ../common/check_profile.py --kernel axpy_vector \
	    --types $(KERNEL_TYPES) $<

help:
	@sed -n '1,/^$$/p' Makefile | sed 's/^# \{0,1\}//'

clean:
	rm -rf build
