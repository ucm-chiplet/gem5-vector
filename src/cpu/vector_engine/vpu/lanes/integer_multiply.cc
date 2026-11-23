// Copyright (c) 2026 Félix Garcia Narocki (UCM)
// SPDX-License-Identifier: BSD-3-Clause

#include "cpu/vector_engine/vpu/lanes/integer_multiply.hh"

#include "base/logging.hh"

namespace gem5::vector_engine
{

uint64_t
computeIntegerMultiply(ArithmeticOperation operation, uint64_t lhs,
                       uint64_t rhs, uint64_t accumulator)
{
    switch (operation) {
        case ArithmeticOperation::Multiply:
            return lhs * rhs;
        case ArithmeticOperation::MultiplyAdd:
            // vmacc: vd = vs1 * vs2 + vd. Los SEW bits bajos no dependen
            // del signo; la escritura descarta los bits altos del producto.
            return rhs * lhs + accumulator;
        default:
            panic("Operation is not an integer multiplication");
    }
}

} // namespace gem5::vector_engine
