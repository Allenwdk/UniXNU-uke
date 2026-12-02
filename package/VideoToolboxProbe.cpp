/* Publish the 24A446 codec transport after the board's Iris HFI self-test. */
extern "C" int vt_paravirt_attach(void);
/* 1 attached, -1 failed, 0 not reached */
extern "C" volatile int native_vtpv_stats[4];
volatile int native_vtpv_stats[4];


extern "C" void qcom_iris_video_publish(void)
{
    native_vtpv_stats[0] = vt_paravirt_attach() ? -1 : 1;
}
