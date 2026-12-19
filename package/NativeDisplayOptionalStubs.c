#include <stdint.h>
#include <stddef.h>
__attribute__((weak)) void native_adreno_scanout_released(void) {}
__attribute__((weak)) const uint8_t native_adreno_zap_image[1] = {0};
__attribute__((weak)) const uint64_t native_adreno_zap_image_size = 0;
__attribute__((weak)) uint32_t native_ufs_dpu_table(unsigned i) { (void)i; return 0; }
__attribute__((weak)) uint32_t native_ufs_dpu_l2(unsigned i) { (void)i; return 0; }
__attribute__((weak)) volatile uint32_t native_ufs_dpu_atos[4];
__attribute__((weak)) volatile uint32_t native_ufs_dpu_fault_sid;
__attribute__((weak)) int native_ufs_store_readv(const void *runs, uint32_t count) { (void)runs; (void)count; return -1; }
__attribute__((weak)) void sheng_display_standby_notify(int off) { (void)off; }
__attribute__((weak)) int sheng_display_standby_wait_awake(uint32_t timeout) { (void)timeout; return 0; }
__attribute__((weak)) void sheng_dpu_vblank_arm(void) {}
__attribute__((weak)) int sheng_dpu_vblank_register(void (*cb)(void *), void *ctx) { (void)cb; (void)ctx; return -1; }
__attribute__((weak)) void sheng_gpu_note_display_wait(void) {}
__attribute__((weak)) uint32_t native_dpu_retain_ubwc_companion(uint64_t a,uint64_t b) { (void)a;(void)b;return 0; }
__attribute__((weak)) void native_dpu_set_scanout_slot(uint32_t a,uint64_t b,uint64_t c) {(void)a;(void)b;(void)c;}
__attribute__((weak)) int native_dpu_ubwc_companion_matches(uint64_t a,uint64_t b) {(void)a;(void)b;return 0;}
__attribute__((weak)) int native_dpu_ubwc_ready(void) { return 0; }
