# iPadOS 18.6.2 (`22G100`) / Adreno 750 — 120Hz Cross-Generation Performance Report (`0x6bac40c1`)

| Field | Value |
| :--- | :--- |
| **Target OS** | `iPadOS 18.6.2` (`22G100`, Darwin `24.6.0`, `xnu-11417.140.69`, `arm64e`) |
| **Target GPU** | Qualcomm `Adreno 750` (`chip_id = 0x43051401`, Gen7 A7xx) |
| **Shader Cache ABI** | `M2A_SHADER_CACHE_ABI_VER = 11u` |
| **OS Profile** | [`UniXNU-qvanise/os/ipados-18.6.2-22G100`](https://github.com/VeloXNU/UniXNU-qvanise/tree/main/os/ipados-18.6.2-22G100) |
| **Verification Run** | `0x6bac40c1` (`v2-p124-rev46-warm2`, `2026-12-12`) |
| **Headline FPS** | **`120.0 FPS` peak (`CC_DRAG`, `0` drops, `low1=119.7 FPS`)** · **`116.0 FPS` active** · **`105.4 FPS` overall** (`45.80 s`, `7,081` swaps) |
| **GMU HW Preemption** | **`100.0%` (`896 / 896`)** realtime compositor wins (`BOOT_UNLOCK` `96/96`, `NOTIF_DRAG` `800/800`) |
| **Fault / Timeout Status** | `to_total = 0` · `fsr_fault_beats = 0` (`fsr_final = 0x400`) · *(Active tuning: `err_total = 1`; QuartzCore quirk profile `prof=none`)* |

---

## 1. Key Takeaways

1. **Cross-Generation Binary Architecture**: The exact same pure-C11 `metal2adreno` renderer (`ABI 11`, DPU 9.2 UBWC 4.0 direct scanout, Cross-Process UBWC `0x7104`, GMU 4-RB FINEGRAIN hardware preemption, A750 Descriptor Prefetch) powers both **`iPadOS 18.6.2 (22G100)`** and **`iPadOS 27.2.1 (24B156)`**.
2. **Locked-120Hz `CC_DRAG`**: Across `1,199 / 1,199` swaps (`min = 8,307 µs`, `avg = 8,333 µs`, `max = 8,361 µs`), `iPadOS 18.6.2` achieves **`120.0 FPS` avg**, **`0` dropped frames**, and **`low1_fps = 119.7 FPS`**.
3. **100% Preemption Win Rate**: With `HFI_FEATURE_PREEMPTION` active (`NT01_GMU_PREEMPT val=0x5 ok=1`), `896 / 896` realtime compositor preemption opportunities succeed (`BOOT_UNLOCK` `96/96`, `NOTIF_DRAG` `800/800`).

---

## 2. 5-Phase Interactive Breakdown (`0x6bac40c1`)

| Phase | Avg FPS (`active`) | Warm AFPS (`warm_n`) | Drops (`low1 / tot`) | `p50` (µs) | `p99` (µs) | `low1_fps` | `h16 / h33 / h50` | HW Preempt (`win/opp`) | Swaps (`ret/sub`) |
| :--- | :---: | :---: | :---: | :---: | :---: | :---: | :---: | :---: | :---: |
| **`BOOT_UNLOCK`** | **`119.0`** (`118.9`) | `118.8` (`213`) | `2 / 2` | `8,333` | `10,797` | **`60.0`** | `2 / 0 / 0` | **`96 / 96`** | `214 / 215` |
| **`NOTIF_DRAG`** | `88.8` (`110.4`) | `109.2` (`678`) | `2 / 235` | `8,333` | `140,960` | `5.9` | `20 / 18 / 17` | **`800 / 800`** | `798 / 800` |
| **`APP_LIB`** | **`117.8`** (`117.7`) | **`118.5`** (`973`) | `9 / 20` | `8,318` | `16,044` | **`41.3`** | `11 / 2 / 2` | — | `1,085 / 1,085` |
| **`CC_DRAG`** | **`120.0`** (`119.9`) | **`119.9`** (`1,079`) | **`0 / 0`** | `8,322` | **`10,009`** | **`119.7`** | **`0 / 0 / 0`** | — | **`1,199 / 1,199`** |
| **`HOME_SWIPE`** | **`114.2`** (`114.8`) | **`117.2`** (`897`) | `15 / 45` | `8,323` | `26,839` | `24.5` | `14 / 7 / 4` | — | `1,006 / 1,007` |
