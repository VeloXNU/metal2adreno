/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Generation dispatch mapping m2a_chip_info -> A7xx or A8xx gen ops. */
#include "hw/adreno/adreno_gen.h"

const struct adreno_gen_ops *adreno_gen_ops_for_chip(const struct m2a_chip_info *chip) {
    if (chip && chip->gen == M2A_GEN_8XX) {
        return m2a_a8xx_gen_ops();
    }
    return m2a_a7xx_gen_ops();
}
