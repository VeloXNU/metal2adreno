#ifndef M2A_CS_H
#define M2A_CS_H

#include "m2a/m2a.h"

#ifdef __cplusplus
extern "C" {
#endif

#define M2A_PM4_TYPE4_HDR_TAG 0x40000000u
#define M2A_PM4_TYPE7_HDR_TAG 0x70000000u
#define M2A_PM4_MAX_TYPE4_CNT 0x7eu
#define M2A_PM4_MAX_TYPE7_CNT 0x3fffu

struct adreno_gen_ops;

struct m2a_cs {
    uint32_t                   *start;
    uint32_t                   *cur;
    uint32_t                   *end;
    struct m2a_bo              *bo;
    const struct adreno_gen_ops *gen;
    uint32_t                  (*remap_reg)(uint32_t reg);
};

static inline void m2a_cs_bind_gen(struct m2a_cs *cs,
                                   const struct adreno_gen_ops *gen,
                                   uint32_t (*remap_reg)(uint32_t)) {
    if (cs) {
        cs->gen = gen;
        cs->remap_reg = remap_reg;
    }
}

static inline uint32_t m2a_cs_remap_reg(const struct m2a_cs *cs, uint32_t reg) {
    return (cs && cs->remap_reg) ? cs->remap_reg(reg) : reg;
}

m2a_status_t m2a_cs_init(struct m2a_cs *cs, struct m2a_bo *bo);
m2a_status_t m2a_cs_init_slice(struct m2a_cs *cs, struct m2a_bo *bo,
                               uint64_t byte_offset, uint64_t cap_bytes);
m2a_status_t m2a_cs_init_external(struct m2a_cs *cs, uint32_t *buf, uint32_t cap_dwords);
void         m2a_cs_reset(struct m2a_cs *cs);

static inline uint32_t m2a_cs_dwords(const struct m2a_cs *cs) {
    if (!cs || !cs->start || !cs->cur || cs->cur < cs->start) {
        return 0u;
    }
    return (uint32_t)(cs->cur - cs->start);
}

static inline uint32_t m2a_cs_remaining(const struct m2a_cs *cs) {
    if (!cs || !cs->cur || !cs->end || cs->end < cs->cur) {
        return 0u;
    }
    return (uint32_t)(cs->end - cs->cur);
}

static inline bool m2a_cs_reserve(struct m2a_cs *cs, uint32_t dwords) {
    return cs && cs->cur && cs->end && ((size_t)(cs->end - cs->cur) >= (size_t)dwords);
}

static inline uint32_t m2a_pm4_odd_parity(uint32_t v) {
    v ^= v >> 16;
    v ^= v >> 8;
    v ^= v >> 4;
    v &= 0xfu;
    return (~0x6996u >> v) & 1u;
}

static inline uint32_t m2a_pm4_pkt4_hdr(uint32_t reg, uint32_t count) {
    uint32_t c = count & 0x7fu;
    uint32_t r = reg & 0x3ffffu;
    return M2A_PM4_TYPE4_HDR_TAG |
           c |
           (m2a_pm4_odd_parity(c) << 7) |
           (r << 8) |
           (m2a_pm4_odd_parity(r) << 27);
}

static inline uint32_t m2a_pm4_pkt7_hdr(uint32_t opcode, uint32_t count) {
    uint32_t c = count & 0x3fffu;
    uint32_t op = opcode & 0x7fu;
    return M2A_PM4_TYPE7_HDR_TAG |
           c |
           (m2a_pm4_odd_parity(c) << 15) |
           (op << 16) |
           (m2a_pm4_odd_parity(op) << 23);
}

static inline void m2a_cs_emit(struct m2a_cs *cs, uint32_t word) {
    *cs->cur++ = word;
}

static inline void m2a_cs_emit64(struct m2a_cs *cs, uint64_t val) {
    *cs->cur++ = (uint32_t)(val & 0xffffffffu);
    *cs->cur++ = (uint32_t)(val >> 32);
}

static inline void m2a_cs_pkt4_raw(struct m2a_cs *cs, uint32_t reg, uint32_t count) {
    *cs->cur++ = m2a_pm4_pkt4_hdr(reg, count);
}

static inline void m2a_cs_write_reg32_raw(struct m2a_cs *cs, uint32_t reg, uint32_t val) {
    m2a_cs_pkt4_raw(cs, reg, 1u);
    m2a_cs_emit(cs, val);
}

static inline void m2a_cs_write_reg64_raw(struct m2a_cs *cs, uint32_t reg, uint64_t val) {
    m2a_cs_pkt4_raw(cs, reg, 2u);
    m2a_cs_emit64(cs, val);
}

static inline void m2a_cs_pkt4(struct m2a_cs *cs, uint32_t reg, uint32_t count) {
    reg = m2a_cs_remap_reg(cs, reg);
    *cs->cur++ = m2a_pm4_pkt4_hdr(reg, count);
}

static inline void m2a_cs_pkt7(struct m2a_cs *cs, uint32_t opcode, uint32_t count) {
    *cs->cur++ = m2a_pm4_pkt7_hdr(opcode, count);
}

static inline void m2a_cs_write_reg32(struct m2a_cs *cs, uint32_t reg, uint32_t val) {
    m2a_cs_pkt4(cs, reg, 1u);
    m2a_cs_emit(cs, val);
}

static inline void m2a_cs_write_reg64(struct m2a_cs *cs, uint32_t reg, uint64_t val) {
    m2a_cs_pkt4(cs, reg, 2u);
    m2a_cs_emit64(cs, val);
}

#ifdef __cplusplus
}
#endif

#endif /* M2A_CS_H */
