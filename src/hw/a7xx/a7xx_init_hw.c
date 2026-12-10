#include "hw/a7xx/a7xx_pm4.h"

void a7xx_emit_sysmem_ccu_cntl(struct m2a_cs *cs, const struct m2a_chip_info *chip) {
    if (!cs || !m2a_cs_reserve(cs, 16u)) {
        return;
    }
    /* Configure pipelined Sysmem CCU partition inside GMEM (depth@0, color@half_gmem).
     * On A7XX, RB_CCU_CNTL2 is pipelined and needs only CCU clean/inval events (no WFI). */
    uint32_t gmem_sz = (chip && chip->gmem_bytes) ? chip->gmem_bytes : 0x300000u;
    uint32_t color_off = (gmem_sz >= 0x300000u) ? 0x180000u : (gmem_sz / 2u);
    uint32_t color_off_12 = (color_off >> 12) & 0x1ffu;
    uint32_t color_off_hi = (color_off >> 21) & 0x1u;
    uint32_t ccu_cntl2 = (color_off_hi << 2) | (color_off_12 << 23);
    m2a_cs_write_reg32(cs, M2A_REG_A7XX_RB_CCU_CNTL2, ccu_cntl2);

    if (gmem_sz >= 0x300000u) {
        m2a_cs_write_reg32(cs, M2A_REG_A7XX_VPC_ATTR_BUF_SIZE_GMEM, 0x20000u);
        m2a_cs_write_reg32(cs, M2A_REG_A7XX_VPC_ATTR_BUF_BASE_GMEM, 0x1e0000u);
        m2a_cs_write_reg32(cs, M2A_REG_A7XX_PC_ATTR_BUF_SIZE_GMEM, 0x20000u);
    }
}

void a7xx_hw_emit_init_hw(struct m2a_cs *cs, const struct m2a_chip_info *chip) {
    if (!cs || !chip) {
        return;
    }
    if (!m2a_cs_reserve(cs, 256u)) {
        return;
    }

    /* Gen7 initial thread state (Turnip tu6_init_hw): BR + CONCURRENT_BIN_DISABLE */
    a7xx_emit_thread_control_ex(cs, M2A_CP_SET_THREAD_BR, false, true);
    a7xx_emit_event_write7(cs, M2A_VGT_CCU_INVALIDATE_COLOR, 0u, 0u, 0u);
    a7xx_emit_event_write7(cs, M2A_VGT_CCU_INVALIDATE_DEPTH, 0u, 0u, 0u);
    a7xx_emit_event_write7(cs, M2A_VGT_UNK_40, 0u, 0u, 0u);
    a7xx_emit_event_write7(cs, M2A_VGT_CACHE_INVALIDATE7, 0u, 0u, 0u);
    a7xx_emit_wait_for_idle(cs);

    m2a_cs_write_reg32(cs, M2A_REG_A7XX_HLSQ_INVALIDATE_CMD,
                       0x3fu | (1u << 6) | (1u << 7) | (0xffu << 9) | (0xffu << 17));
    a7xx_emit_wait_for_idle(cs);

    /* A750 magic/static registers (Turnip tu6_init_static_regs + a750 table) */
    if (!chip->kernel_protected_regs) {
        m2a_cs_write_reg32(cs, M2A_REG_A7XX_UCHE_CACHE_WAYS, 0u);
    }
    m2a_cs_write_reg32(cs, M2A_REG_A7XX_UCHE_UNKNOWN_0E10, 0u);
    m2a_cs_write_reg32(cs, M2A_REG_A7XX_UCHE_UNKNOWN_0E11, 0x80u);
    m2a_cs_write_reg32(cs, M2A_REG_A7XX_UCHE_UNKNOWN_0E12, 0x40000000u);
    if (!chip->kernel_protected_regs) {
        m2a_cs_write_reg32(cs, M2A_REG_A7XX_UCHE_CLIENT_PF, 0u);
    }

    m2a_cs_write_reg32(cs, M2A_REG_A7XX_RB_DBG_ECO_CNTL, 0x00000001u);
    m2a_cs_write_reg32(cs, M2A_REG_A7XX_RB_UNKNOWN_8E01, 0u);
    m2a_cs_write_reg32(cs, M2A_REG_A7XX_RB_UNKNOWN_8899, 0u);
    m2a_cs_write_reg32(cs, M2A_REG_A7XX_RB_UNKNOWN_88F5, 0u);
    m2a_cs_write_reg32(cs, M2A_REG_A7XX_RB_UNKNOWN_8C34, 0u);

    m2a_cs_write_reg32(cs, M2A_REG_A7XX_SP_FLOAT_CNTL, 0u);
    m2a_cs_write_reg32(cs, M2A_REG_A7XX_SP_DBG_ECO_CNTL, 0x10000000u);
    m2a_cs_write_reg32(cs, M2A_REG_A7XX_SP_PERFCTR_ENABLE, 0x3fu);
    m2a_cs_write_reg32(cs, M2A_REG_A7XX_TPL1_DBG_ECO_CNTL, 0x11100000u);
    m2a_cs_write_reg32(cs, M2A_REG_A7XX_VPC_DBG_ECO_CNTL, 0x02000000u);
    m2a_cs_write_reg32(cs, M2A_REG_A7XX_GRAS_DBG_ECO_CNTL, 0x00004800u);
    m2a_cs_write_reg32(cs, M2A_REG_A7XX_SP_CHICKEN_BITS, 0x10000400u);
    m2a_cs_write_reg32(cs, M2A_REG_A7XX_SP_UNKNOWN_B182, 0u);
    m2a_cs_write_reg32(cs, M2A_REG_A7XX_SP_UNKNOWN_B183, 0u);
    m2a_cs_write_reg32(cs, M2A_REG_A7XX_SP_UNKNOWN_A9A8, 0u);
    m2a_cs_write_reg32(cs, M2A_REG_A7XX_SP_PS_ALIASED_COMPONENTS_CONTROL, 0u);
    m2a_cs_write_reg32(cs, M2A_REG_A7XX_SP_PS_ALIASED_COMPONENTS, 0u);
    m2a_cs_write_reg32(cs, M2A_REG_A7XX_SP_UNKNOWN_AE06, 0u);
    m2a_cs_write_reg32(cs, M2A_REG_A7XX_SP_UNKNOWN_AE08, 0u);
    m2a_cs_write_reg32(cs, M2A_REG_A7XX_SP_UNKNOWN_AE09, 0x00431800u);
    m2a_cs_write_reg32(cs, M2A_REG_A7XX_SP_UNKNOWN_AE0A, 0x00800000u);
    m2a_cs_write_reg32(cs, M2A_REG_A7XX_SP_UNKNOWN_AE6A, 0u);
    m2a_cs_write_reg32(cs, M2A_REG_A7XX_SP_UNKNOWN_AE6B, 0x80u);
    m2a_cs_write_reg32(cs, M2A_REG_A7XX_SP_UNKNOWN_AE6C, 0u);
    m2a_cs_write_reg32(cs, M2A_REG_A7XX_SP_UNKNOWN_AE73, 0u);
    m2a_cs_write_reg32(cs, M2A_REG_A7XX_SP_UNKNOWN_AB01, 0u);
    m2a_cs_write_reg32(cs, M2A_REG_A7XX_SP_UNKNOWN_AB02, 0u);
    m2a_cs_write_reg32(cs, M2A_REG_A7XX_SP_UNKNOWN_AB22, 0u);
    m2a_cs_write_reg32(cs, M2A_REG_A7XX_SP_UNKNOWN_B310, 0u);
    m2a_cs_write_reg64(cs, M2A_REG_A7XX_SP_UNKNOWN_0CE2, 0ULL);
    m2a_cs_write_reg64(cs, M2A_REG_A7XX_SP_UNKNOWN_0CE4, 0ULL);
    m2a_cs_write_reg64(cs, M2A_REG_A7XX_SP_UNKNOWN_0CE6, 0ULL);

    m2a_cs_write_reg32(cs, M2A_REG_A7XX_PC_DBG_ECO_CNTL, 0x00100000u);
    m2a_cs_write_reg32(cs, M2A_REG_A7XX_PC_UNKNOWN_9E24, 0x01585600u);
    m2a_cs_write_reg32(cs, M2A_REG_A7XX_PC_MODE_CNTL, 0x00003f1fu);
    m2a_cs_write_reg32(cs, M2A_REG_A7XX_PC_UNKNOWN_9E72, 0u);
    m2a_cs_write_reg32(cs, M2A_REG_A7XX_VFD_UNKNOWN_A600, 0x00008000u);
    m2a_cs_write_reg32(cs, M2A_REG_A7XX_GRAS_UNKNOWN_8120, 0x09510840u);
    m2a_cs_write_reg32(cs, M2A_REG_A7XX_GRAS_UNKNOWN_8121, 0x00000a62u);
    m2a_cs_write_reg32(cs, M2A_REG_A7XX_GRAS_UNKNOWN_8008, 0u);
    m2a_cs_write_reg32(cs, M2A_REG_A7XX_GRAS_UNKNOWN_8009, 0u);
    m2a_cs_write_reg32(cs, M2A_REG_A7XX_GRAS_UNKNOWN_800A, 0u);
    m2a_cs_write_reg32(cs, M2A_REG_A7XX_GRAS_UNKNOWN_800B, 0u);
    m2a_cs_write_reg32(cs, M2A_REG_A7XX_GRAS_UNKNOWN_800C, 0u);
    m2a_cs_write_reg32(cs, M2A_REG_A7XX_GRAS_UNKNOWN_80A7, 0u);
    m2a_cs_write_reg32(cs, M2A_REG_A7XX_GRAS_UNKNOWN_80AF, 0u);
    m2a_cs_write_reg32(cs, M2A_REG_A7XX_GRAS_UNKNOWN_8110, 0u);

    /* Userspace-safe Gen7 shader/graphics static initialization */
    m2a_cs_write_reg32(cs, M2A_REG_A7XX_SP_MODE_CONTROL, 0x5u);
    m2a_cs_write_reg32(cs, M2A_REG_A7XX_SP_TP_MODE_CNTL, 0xa2u);
    m2a_cs_write_reg32(cs, M2A_REG_A7XX_HLSQ_CONTROL_5_REG, 0xfcu);
    m2a_cs_write_reg32(cs, M2A_REG_A7XX_VFD_ADD_OFFSET, 0x1u);
    m2a_cs_write_reg32(cs, M2A_REG_A7XX_VFD_MODE_CNTL, 0u);
    m2a_cs_write_reg32(cs, M2A_REG_A7XX_RB_ALPHA_CONTROL, 0u);
    m2a_cs_write_reg32(cs, M2A_REG_A7XX_RB_UNKNOWN_8811, 0x10u);
    m2a_cs_write_reg32(cs, M2A_REG_A7XX_RB_UNKNOWN_8818, 0u);
    m2a_cs_write_reg32(cs, M2A_REG_A7XX_RB_UNKNOWN_88F0, 0u);
    m2a_cs_write_reg32(cs, M2A_REG_A7XX_VPC_POINT_COORD_INVERT, 0u);
    m2a_cs_write_reg32(cs, M2A_REG_A7XX_VPC_UNKNOWN_9300, 0u);
    m2a_cs_write_reg32(cs, M2A_REG_A7XX_VPC_UNKNOWN_9602, 0u);
    m2a_cs_write_reg32(cs, M2A_REG_A7XX_VPC_SO_DISABLE, 0x1u);
    m2a_cs_write_reg32(cs, M2A_REG_A7XX_VPC_SO_CNTL, 0u);
    m2a_cs_write_reg32(cs, M2A_REG_A7XX_VPC_SO_STREAM_CNTL, 0u);
    m2a_cs_write_reg32(cs, M2A_REG_A7XX_PC_SO_STREAM_CNTL, 0u);
    m2a_cs_write_reg32(cs, M2A_REG_A7XX_PC_TESS_PARAM_SIZE, 128u * 1024u);
    m2a_cs_write_reg32(cs, M2A_REG_A7XX_PC_TESS_FACTOR_SIZE, 8u * 1024u);
    m2a_cs_write_reg32(cs, M2A_REG_A7XX_SP_FS_CTRL_REG0, 0u);
    /* A7xx HLSQ_VS_CNTL_CONSTLEN has shr=2 (units of 4 vec4s); 8 vec4s encodes as 2. */
    m2a_cs_write_reg32(cs, M2A_REG_A7XX_HLSQ_VS_CNTL, ((8u >> 2) & 0xffu) | (1u << 8));
    m2a_cs_write_reg32(cs, M2A_REG_A7XX_SP_HS_CONFIG, 0u);
    m2a_cs_write_reg32(cs, M2A_REG_A7XX_HLSQ_HS_CNTL, 0u);
    m2a_cs_write_reg32(cs, M2A_REG_A7XX_SP_DS_CONFIG, 0u);
    m2a_cs_write_reg32(cs, M2A_REG_A7XX_HLSQ_DS_CNTL, 0u);
    m2a_cs_write_reg32(cs, M2A_REG_A7XX_SP_GS_CONFIG, 0u);
    m2a_cs_write_reg32(cs, M2A_REG_A7XX_HLSQ_GS_CNTL, 0u);
    m2a_cs_write_reg32(cs, M2A_REG_A7XX_VFD_CONTROL_2, 0x0000fcfcu);
    m2a_cs_pkt4(cs, M2A_REG_A7XX_VFD_CONTROL_3, 3u);
    m2a_cs_emit(cs, 0xfcfcfcfcu);
    m2a_cs_emit(cs, 0x000000fcu);
    m2a_cs_emit(cs, 0x0000fcfcu);

    m2a_cs_pkt4(cs, M2A_REG_A7XX_TPL1_BICUBIC_WEIGHTS_TABLE_0, 5u);
    m2a_cs_emit(cs, 0u);
    m2a_cs_emit(cs, 0x3fe05ff4u);
    m2a_cs_emit(cs, 0x3fa0ebeeu);
    m2a_cs_emit(cs, 0x3f5193edu);
    m2a_cs_emit(cs, 0x3f0243f0u);

    /* A7XX static RB_CCU_CNTL (set once with WFI; per-RP switches only write pipelined RB_CCU_CNTL2):
     *   GMEM_FAST_CLEAR_DISABLE (bit 0) = 0
     *   CONCURRENT_RESOLVE_MODE (bits 2..3) = 2 (CONCURRENT_RESOLVE_MODE_2)
     *   CONCURRENT_UNRESOLVE_MODE (bits 5..6) = 3 (CONCURRENT_UNRESOLVE_MODE_FULL) */
    m2a_cs_write_reg32(cs, M2A_REG_A7XX_RB_CCU_CNTL, (2u << 2) | (3u << 5));
    a7xx_emit_wait_for_idle(cs);

    a7xx_emit_sysmem_ccu_cntl(cs, chip);
    a7xx_emit_disable_draw_states(cs);

    if (chip->kernel_protected_regs) {
        /*
         * Under Android KGSL, CP_PROTECT restricts RBBM, UCHE, and NC_MODE_CNTL
         * configuration to kernel initialization. Skip privileged registers.
         */
        return;
    }

    /* Non-coherent UBWC/cache mode control registers (offsets from Mesa 25.0.7 XML) */
    uint32_t nc_mode = (chip->highest_bank_bit & 0x3u) << 1;
    m2a_cs_write_reg32(cs, M2A_REG_A7XX_RBBM_NC_MODE_CNTL, nc_mode);
    m2a_cs_write_reg32(cs, M2A_REG_A7XX_GRAS_NC_MODE_CNTL, nc_mode);
    m2a_cs_write_reg32(cs, M2A_REG_A7XX_RB_NC_MODE_CNTL, nc_mode);
    m2a_cs_write_reg32(cs, M2A_REG_A7XX_SP_NC_MODE_CNTL, nc_mode);
    m2a_cs_write_reg32(cs, M2A_REG_A7XX_TPL1_NC_MODE_CNTL, nc_mode);

    /* UCHE configuration parameterized strictly by runtime chip_info */
    m2a_cs_write_reg64(cs, M2A_REG_A7XX_UCHE_TRAP_BASE, chip->uche_trap_base);
    m2a_cs_write_reg64(cs, M2A_REG_A7XX_UCHE_WRITE_RANGE_MAX,
                       chip->va_start + chip->va_size - 1ULL);

    if (chip->gpu_id >= 750u) {
        /* Turnip freedreno_devices.py A750 magic_raw: VPC registers 0x930a=0, 0x960a=1. */
        m2a_cs_write_reg32(cs, 0x930au, 0u);
        m2a_cs_write_reg32(cs, 0x960au, 1u);
    }
}

void a7xx_hw_emit_border_color_base(struct m2a_cs *cs, uint64_t border_color_iova) {
    if (!cs || !m2a_cs_reserve(cs, 6u)) {
        return;
    }
    m2a_cs_write_reg64(cs, M2A_REG_A7XX_SP_TP_BORDER_COLOR_BASE_ADDR, border_color_iova);
    m2a_cs_write_reg64(cs, M2A_REG_A7XX_SP_PS_TP_BORDER_COLOR_BASE_ADDR, border_color_iova);
}
