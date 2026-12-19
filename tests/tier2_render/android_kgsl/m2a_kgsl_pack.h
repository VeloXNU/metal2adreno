#ifndef M2A_KGSL_PACK_H
#define M2A_KGSL_PACK_H

#include "m2a/m2a.h"

#ifdef __cplusplus
extern "C" {
#endif

int m2a_kgsl_run_pack(struct m2a_device *dev, void *kgsl,
                      const char *pack_path, const char *out_path,
                      int verbose);

int m2a_kgsl_run_tiled_self_test(struct m2a_device *dev);

#ifdef __cplusplus
}
#endif

#endif /* M2A_KGSL_PACK_H */
