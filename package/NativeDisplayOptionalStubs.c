#include <stdint.h>
#include <stddef.h>
__attribute__((weak)) void native_adreno_scanout_released(void) {}
__attribute__((weak)) const uint8_t native_adreno_zap_image[1] = {0};
__attribute__((weak)) const uint64_t native_adreno_zap_image_size = 0;
__attribute__((weak)) uint32_t native_ufs_dpu_table(unsigned i) { (void)i; return 0; }
__attribute__((weak)) uint32_t native_ufs_dpu_l2(unsigned i) { (void)i; return 0; }
__attribute__((weak)) volatile uint32_t native_ufs_dpu_atos[4];
__attribute__((weak)) volatile uint32_t native_ufs_dpu_fault_sid;
struct NativeUfsStoreRunStub { uint64_t rel; uint32_t blocks; void *dst; };
extern int native_ufs_store_read(uint64_t rel, uint32_t blocks, void *dst);
__attribute__((weak)) int native_ufs_store_readv(const void *runs, uint32_t count) {
    const struct NativeUfsStoreRunStub *list = (const struct NativeUfsStoreRunStub *)runs;
    if (!list || !count || count > 16) return 0;
    for (uint32_t i = 0; i < count; ++i) {
        if (!native_ufs_store_read(list[i].rel, list[i].blocks, list[i].dst)) return 0;
    }
    return 1;
}
__attribute__((weak)) void sheng_display_standby_notify(int off) { (void)off; }
__attribute__((weak)) void sheng_display_standby_wait_awake(void) {}
__attribute__((weak)) void sheng_dpu_vblank_arm(_Bool enable) { (void)enable; }
__attribute__((weak)) int sheng_dpu_vblank_register(void (*cb)(void *), void *ctx) { (void)cb; (void)ctx; return -1; }
__attribute__((weak)) uint64_t sheng_dpu_vblank_last_abs(void) { return 0; }
__attribute__((weak)) void sheng_gpu_note_display_wait(void) {}
__attribute__((weak)) _Bool native_dpu_retain_ubwc_companion(uint64_t anchor_pa, void **out_comp,
    uint32_t *out_total, uint32_t *out_pixel_off, uint32_t *out_pixel_pitch, uint32_t *out_flag_pitch) {
    (void)anchor_pa; (void)out_comp; (void)out_total; (void)out_pixel_off; (void)out_pixel_pitch; (void)out_flag_pitch;
    return 0;
}
__attribute__((weak)) void native_dpu_set_scanout_slot(unsigned slot, uint64_t physical) { (void)slot; (void)physical; }
__attribute__((weak)) _Bool native_dpu_ubwc_companion_matches(uint64_t anchor_pa, const void *comp_desc, _Bool cur_active) {
    (void)anchor_pa;
    return !comp_desc && !cur_active;
}
__attribute__((weak)) _Bool native_dpu_ubwc_ready(void) { return 0; }
