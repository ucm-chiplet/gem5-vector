// Copyright (c) 2026 Félix Garcia Narocki (UCM)
// SPDX-License-Identifier: BSD-3-Clause

#ifndef __CPU_VECTOR_ENGINE_VPU_LANES_INTEGER_MULTIPLY_HH__
#define __CPU_VECTOR_ENGINE_VPU_LANES_INTEGER_MULTIPLY_HH__

#include <cstdint>

#include "cpu/vector_engine/common/vector_types.hh"

namespace gem5::vector_engine
{

/**
 * Calcula un elemento de la multiplicación entera, vmul o vmacc.
 *
 * Es la única definición de su semántica: la usan la ALU y, con
 * IntegerMultiplyUnit::Fpu (fase 3.1-C del hito 3), la FPU. lhs es vs2,
 * rhs es vs1 o el escalar normalizado por CPU y accumulator el valor
 * previo de vd en MultiplyAdd (Multiply lo ignora).
 *
 * Se calcula en uint64_t, aritmética módulo 2^64 sin overflow con signo
 * del host. Los SEW bits bajos del resultado no dependen del signo, por
 * eso el comando no lo declara; quien escribe el elemento descarta los
 * bits altos (ElementCodec::write).
 *
 * Referencia: RVV 1.0, edición 20240411, Vector Single-Width Integer
 * Multiply Instructions (vmul) y Vector Single-Width Integer Multiply-Add
 * Instructions (vmacc: vd = vs1 * vs2 + vd).
 */
uint64_t computeIntegerMultiply(ArithmeticOperation operation, uint64_t lhs,
                                uint64_t rhs, uint64_t accumulator);

} // namespace gem5::vector_engine

#endif // __CPU_VECTOR_ENGINE_VPU_LANES_INTEGER_MULTIPLY_HH__
