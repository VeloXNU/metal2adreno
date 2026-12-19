/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Top-level Adreno HW ops dispatch across Gen7 (A7xx) and Gen8 (A8xx). */
#include "m2a/m2a.h"

const struct m2a_hw_ops *m2a_hw_ops_for_chip(const struct m2a_chip_info *chip) {
    if (chip && chip->gen == M2A_GEN_8XX) {
        return m2a_a8xx_hw_ops();
    }
    return m2a_a7xx_hw_ops();
}
