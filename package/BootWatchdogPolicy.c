// SPDX-License-Identifier: MIT
// Explicit temporary bring-up policy for an unavailable watchdog backend.
// Runs after writable scratch Data mounts, before the unchanged launchd exec.
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/proc.h>
#include <sys/sysproto.h>
#include <sys/fcntl.h>
#include <sys/stat.h>
#include <pexpert/pexpert.h>
#include <kern/thread.h>
#include <kern/startup.h>
#include <kern/clock.h>
#include <kern/sched_prim.h>
#include <mach/mach_time.h>

static const char policy_head[] =
 "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
 "<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" \"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n"
 "<plist version=\"1.0\"><dict>";
static const char policy_watchdogd[]="<key>com.apple.watchdogd</key><true/><key>com.apple.watchdog</key><true/>";
// Bring-up isolation: hardware stacks show identityservicesd, contextstored and locationd in a
// cycle of synchronous XPC waits. A disabled job makes its Mach service lookups fail instead of hang.
// sheng-disable-jobs=<label>[,<label>...] (restricted label characters, bounded length).
static const char policy_tail[]="</dict></plist>\n";
// sheng-lite=1: jobs that only reach for the network, iCloud or the photo library and have nothing to do on this tablet (no radios, no accounts),
// all of which start at the first boot of a fresh Data and compete with SpringBoard for the CPU and for memory.
// Leave CommCenter available: the cellular and noncellular plists share a label,
// and SpringBoard needs the noncellular job's XPC endpoints on Uke.
static const char lite_bluetooth_job[]="com.apple.bluetoothd";
static const char lite_jobs[]=
 "com.apple.identityservicesd,com.apple.locationd,"
 "com.apple.photoanalysisd,com.apple.mediaanalysisd,com.apple.mediastream.mstreamd,com.apple.icloud.searchpartyd,"
 "com.apple.findmy.findmybeaconingd,com.apple.familycircled,com.apple.financed,com.apple.softwareupdateservicesd,"
 "com.apple.ndoagent,com.apple.biomesyncd,com.apple.email.maild,com.apple.amsengagementd,com.apple.adid,com.apple.eyereliefd,"
 // Crash or respawn loops seen on hardware (int-176): fairplayd.A2 is KeepAlive and exits at once (22 launches in 6 minutes), passd crashes,
 // obliteration is a data-wipe daemon with nothing to do here. IconServices stays enabled
 // as in current upstream: both system icons and widget resources need the real service.
 "com.apple.fairplayd.A2,com.apple.passd,com.apple.mobile.obliteration,com.apple.coreduetd,"
 // No camera backend on Uke; upstream also suppresses this persistent GPU client.
 "com.apple.cameracaptured,"
 // PosterBoard fetches the wallpaper gallery configuration from duetexpertd.
 // Upstream sheng lite-mode background load policy (d4c299b, 25a0eaa).
 // Clock's timer control needs the VoiceShortcuts Mach service from siriactionsd.
 "com.apple.PerfPowerServices,com.apple.PerfPowerServicesExtended,com.apple.perfpowermetricd,com.apple.siriinferenced,"
 "com.apple.siriknowledged,com.apple.modelcatalogd";
// Upstream board defaults are parsed after the command line (which wins).
// The existing owner Data volume is unencrypted: retain the file-protection
// class metadata callers set, using the already linked VFS compatibility path.
/* Built-in macOS 27.3 arguments aligned with upstream UniXNU-sheng.
 * Command-line arguments override these defaults; Uke-specific Gunyah watchdog
 * handling remains below in uke_gunyah_wdt_pet_thread(). */
char PE_builtin_boot_args[] =
    "owner-staged-apps=1 owner-dataprotect=1 uefi-watchdog=1"
    " disable-jobs=com.apple.cameracaptured,com.apple.ReportMemoryException"
    " sched_preemption_disable_debug_mode=0 interrupt-masked-debug-mode=0 validation_disables=0x11040"
#if defined(XNU_TARGET_OS_OSX) && XNU_TARGET_OS_OSX
    " timebase-user=1 cs-lazy=1 armcpu-edge=1 armcpu-self-ipi=1 boot-payload-release=1"
    " gpu-pool=0 exec-env=iconservicesagent:CI_ENABLE_MPS=0"
    " vmm-hide=adid,fairplayd,fairplaydeviceidentityd,akd,corebrightnessd,apsd,identityservicesd,imagent,AirPlayXPCHelper,AirPlayUIAgent,sharingd,rapportd,ControlCenter,wifip2pd"
    " gpu-owned-coherent=1 gpu-bundle-system=1 disable-watchdogd=1 offline-legacy-cpu-present=1"
    " platform-sleep=1 platform-sleep-psci=0x41000044 darkwake=1 gop-timed-present=1 kernel_stack_pages=2"
#else
    " cs-lazy=1 boot-payload-release=1 armcpu-edge=1 armcpu-self-ipi=1"
#endif
    ;
static char policy[2048],jobs[200];
volatile int sheng_watchdog_policy_status=-1;

// sheng-setup=1 or sheng-data-reset=2 (the install entry's "show Hello" choice): remove Setup's completion flags once, so this boot shows the Hello page.
// iPadOS writes them again when Setup finishes, so later boots do not show it. Absent files are fine.
static int sheng_boot_setup_reset(proc_t p,uint64_t scratch) {
 static const char *const files[]={
  "/private/var/mobile/Library/Preferences/com.apple.purplebuddy.plist",
  "/private/var/mobile/Library/Preferences/com.apple.purplebuddy.notbackedup.plist"};
 for(unsigned i=0;i<sizeof(files)/sizeof(files[0]);++i) {
  int32_t result=0;
  int error=copyout(files[i],scratch,strlen(files[i])+1);
  if(error)return error;
  struct unlink_args rm={.path=scratch};
  error=unlink(p,&rm,&result);
  if(error && error!=ENOENT)return error;
 }
 return 0;
}

// One comma-separated label at *c into the policy as a disabled key; advances *c past it.
static int append_job(const char **cursor) {
 const char *c=*cursor,*e=c;while(*e && *e!=',')++e;
 if(e>c) {
  if(strlcat(policy,"<key>",sizeof(policy))>=sizeof(policy))return EINVAL;
  size_t at=strlen(policy);if(at+(size_t)(e-c)+1>=sizeof(policy))return EINVAL;
  memcpy(policy+at,c,(size_t)(e-c));policy[at+(size_t)(e-c)]=0;
  if(strlcat(policy,"</key><true/>",sizeof(policy))>=sizeof(policy))return EINVAL;
 }
 *cursor=*e?e+1:e;return 0;
}

// The boot-log archive compiles against the exported headers only; the
// scheduler entry point and priority below are private osfmk declarations.
extern kern_return_t kernel_thread_start_priority(thread_continue_t continuation,
                                                  void *parameter, int priority,
                                                  thread_t *new_thread);
#define BASEPRI_PREEMPT 92

// The device runs under Gunyah and the hypervisor keeps a virtual watchdog for
// this VM. Android's gh_virt_wdt pets it from a timer; the UEFI pet only covers
// the firmware handoff, and the CPU display renderer can take minutes, so keep
// petting it from a kernel thread even when boot-progress is compiled out.
static volatile unsigned uke_gunyah_wdt_pets;
static volatile int uke_gunyah_wdt_last;
static uint64_t uke_gunyah_wdt_deadline;
static bool uke_gunyah_wdt_petting;

void uke_gunyah_wdt_sleep_tick(void);
void uke_gunyah_wdt_sleep_tick(void) {
 if (!__atomic_load_n(&uke_gunyah_wdt_petting, __ATOMIC_ACQUIRE) ||
     (uke_gunyah_wdt_deadline && mach_absolute_time() >= uke_gunyah_wdt_deadline)) return;
 register uint64_t x0 __asm("x0")=0x86000007;
 register uint64_t x1 __asm("x1")=0;
 register uint64_t x2 __asm("x2")=0;
 register uint64_t x3 __asm("x3")=0;
 register uint64_t x4 __asm("x4")=0;
 register uint64_t x5 __asm("x5")=0;
 register uint64_t x6 __asm("x6")=0;
 register uint64_t x7 __asm("x7")=0;
 __asm__ volatile("smc #0" : "+r"(x0) : "r"(x1),"r"(x2),"r"(x3),"r"(x4),"r"(x5),"r"(x6),"r"(x7) : "memory");
 __atomic_store_n(&uke_gunyah_wdt_last, (int)x0, __ATOMIC_RELAXED);
 __atomic_fetch_add(&uke_gunyah_wdt_pets, 1u, __ATOMIC_RELAXED);
}

// Platform sleep's deep wait (ArmCpu platform-sleep-psci, ported from UniXNU-sheng BootReset.c):
// disable the Gunyah hypervisor watchdog while the boot core loses power, then re-enable and ping on wake.
// Returns 0 if disabled (or not petting), else Gunyah's refusal so ArmCpu safely declines PSCI powerdown.
volatile int32_t uke_gunyah_wdt_sleep[3]; // [0] disabled count, [1] re-enabled count, [2] last control rc
static unsigned uke_gunyah_wdt_sleep_off;
static int32_t uke_gunyah_wdt_control(uint64_t action) {
 register uint64_t x0 __asm("x0")=0x86000005;
 register uint64_t x1 __asm("x1")=action;
 register uint64_t x2 __asm("x2")=0;
 register uint64_t x3 __asm("x3")=0;
 register uint64_t x4 __asm("x4")=0;
 register uint64_t x5 __asm("x5")=0;
 register uint64_t x6 __asm("x6")=0;
 register uint64_t x7 __asm("x7")=0;
 __asm__ volatile("smc #0" : "+r"(x0), "+r"(x1) : "r"(x2),"r"(x3),"r"(x4),"r"(x5),"r"(x6),"r"(x7) : "memory");
 return (int32_t)x0;
}
int uke_gunyah_wdt_sleep_suspend(void);
int uke_gunyah_wdt_sleep_suspend(void) {
 if (!__atomic_load_n(&uke_gunyah_wdt_petting, __ATOMIC_ACQUIRE) ||
     (uke_gunyah_wdt_deadline && mach_absolute_time() >= uke_gunyah_wdt_deadline)) return 0;
 const int32_t rc = uke_gunyah_wdt_control(2);
 uke_gunyah_wdt_sleep[2] = rc;
 if (rc != 0) return rc;
 uke_gunyah_wdt_sleep_off = 1;
 uke_gunyah_wdt_sleep[0] = uke_gunyah_wdt_sleep[0] + 1;
 return 0;
}
void uke_gunyah_wdt_sleep_resume(void);
void uke_gunyah_wdt_sleep_resume(void) {
 if (!uke_gunyah_wdt_sleep_off) return;
 uke_gunyah_wdt_sleep_off = 0;
 uke_gunyah_wdt_sleep[2] = uke_gunyah_wdt_control(3);
 uke_gunyah_wdt_sleep_tick();
 uke_gunyah_wdt_sleep[1] = uke_gunyah_wdt_sleep[1] + 1;
}

static void uke_gunyah_wdt_pet_thread(void *arg, wait_result_t result) {
 (void)arg;(void)result;
 __atomic_store_n(&uke_gunyah_wdt_petting, true, __ATOMIC_RELEASE);
 while (!uke_gunyah_wdt_deadline || mach_absolute_time() < uke_gunyah_wdt_deadline) {
  uke_gunyah_wdt_sleep_tick();
  assert_wait_timeout((event_t)&uke_gunyah_wdt_pet_thread,THREAD_UNINT,1000,NSEC_PER_MSEC);
  thread_block(THREAD_CONTINUE_NULL);
 }
 __atomic_store_n(&uke_gunyah_wdt_petting, false, __ATOMIC_RELEASE);
}
// Printing lives on its own thread: kprintf can block on the video console
// once the display stack owns the panel, and that must never stop the pets.
static void uke_gunyah_wdt_log_thread(void *arg, wait_result_t result) {
 (void)arg;(void)result;
 for (;;) {
  uint64_t ns=0;absolutetime_to_nanoseconds(mach_absolute_time(),&ns);
  printf("sheng bring-up Gunyah watchdog pets=%u last=%d t=%llus\n",
   __atomic_load_n(&uke_gunyah_wdt_pets, __ATOMIC_RELAXED),
   __atomic_load_n(&uke_gunyah_wdt_last, __ATOMIC_RELAXED),(unsigned long long)(ns/1000000000ULL));
  assert_wait_timeout((event_t)&uke_gunyah_wdt_log_thread,THREAD_UNINT,10000,NSEC_PER_MSEC);
  thread_block(THREAD_CONTINUE_NULL);
 }
}
static int uke_gunyah_wdt_started;
static void uke_gunyah_wdt_start(uint32_t autoreset) {
 thread_t thread;
 if(uke_gunyah_wdt_started)return;
 uke_gunyah_wdt_started=1;
 if (autoreset) {
  const uint64_t ns = ((uint64_t)autoreset + 60) * 1000000000ULL;
  uint64_t ticks;
  nanoseconds_to_absolutetime(ns, &ticks);
  uke_gunyah_wdt_deadline = mach_absolute_time() + ticks;
 }
 // Raise the hypervisor bite time before petting: a kernel hang then shows as
 // a long freeze instead of a reset 30 s later, which separates a hang from
 // a power/PMIC reset. 0xffff is the cookie UEFI passes for the same call.
 {
  register uint64_t x0 __asm("x0")=0x86000008;
  register uint64_t x1 __asm("x1")=0xffff;
  register uint64_t x2 __asm("x2")=autoreset ? 60000 : 300000;
  register uint64_t x3 __asm("x3")=0;
  register uint64_t x4 __asm("x4")=0;
  register uint64_t x5 __asm("x5")=0;
  register uint64_t x6 __asm("x6")=0;
  register uint64_t x7 __asm("x7")=0;
  __asm__ volatile("smc #0" : "+r"(x0), "+r"(x1) : "r"(x2),"r"(x3),"r"(x4),"r"(x5),"r"(x6),"r"(x7) : "memory");
  printf("sheng bring-up Gunyah watchdog bite=%u status=%d\n", autoreset ? 60000u : 300000u, (int)x0);
 }
 kern_return_t started=kernel_thread_start_priority(uke_gunyah_wdt_pet_thread,0,BASEPRI_PREEMPT,&thread);
 if(started==KERN_SUCCESS){thread_deallocate(thread);printf("sheng bring-up Gunyah watchdog pet thread started\n");}
 else printf("sheng bring-up Gunyah watchdog pet thread failed: %d\n",(int)started);
 started=kernel_thread_start_priority(uke_gunyah_wdt_log_thread,0,BASEPRI_PREEMPT,&thread);
 if(started==KERN_SUCCESS)thread_deallocate(thread);
 else printf("sheng bring-up Gunyah watchdog log thread failed: %d\n",(int)started);
}

extern int boot_reset_probe(char *, unsigned) __attribute__((weak_import));
extern int boot_reset_mark_bootloader(char *, unsigned) __attribute__((weak_import));
extern char boot_log_autoreset_text[200] __attribute__((weak_import));

static void uke_autoreset_arm(void) {
 uint32_t seconds = 0;
 if (!PE_parse_boot_argn("autoreset", &seconds, sizeof seconds) || !seconds) return;
 if (!boot_reset_probe || !boot_reset_mark_bootloader || !&boot_log_autoreset_text) return;
 if (boot_reset_probe(boot_log_autoreset_text, sizeof boot_log_autoreset_text)) return;
 if (boot_reset_mark_bootloader(boot_log_autoreset_text, sizeof boot_log_autoreset_text)) return;
 uke_gunyah_wdt_start(seconds);
}
STARTUP(EARLY_BOOT, STARTUP_RANK_FIRST, uke_autoreset_arm);

int sheng_boot_watchdog_policy(void *process, uint64_t scratch) {
 proc_t p=process;
 int enabled=0,error=0,fd=-1;int32_t result=0;
 uke_gunyah_wdt_start(0);
 PE_parse_boot_argn("sheng-disable-watchdogd",&enabled,sizeof(enabled));
 if(!PE_parse_boot_argn("sheng-disable-jobs",jobs,sizeof(jobs)))jobs[0]=0;jobs[sizeof(jobs)-1]=0;
 int lite=0;PE_parse_boot_argn("sheng-lite",&lite,sizeof(lite));if(lite!=1)lite=0;
 if(enabled!=1)enabled=0;
 for(const char *c=jobs;*c;++c)if(!((*c>='a'&&*c<='z')||(*c>='A'&&*c<='Z')||(*c>='0'&&*c<='9')||*c=='.'||*c=='-'||*c==','))return EINVAL;
 int setup=0,reset=0;
 PE_parse_boot_argn("sheng-setup",&setup,sizeof(setup));
 PE_parse_boot_argn("sheng-data-reset",&reset,sizeof(reset));   // 2 = erase Data and show the Hello page; 1 = erase Data, Setup stays skipped
 if(reset==2)setup=1;
 if(setup==1 && (error=sheng_boot_setup_reset(p,scratch))) {
  sheng_watchdog_policy_status=error;
  printf("sheng setup flags reset failed: %d\n",error);
  return error;
 }
 if(setup==1)printf("sheng setup flags reset: Hello page on this boot\n");
 if(!enabled && !jobs[0] && !lite)return 0;
 policy[0]=0;strlcat(policy,policy_head,sizeof(policy));
 if(enabled)strlcat(policy,policy_watchdogd,sizeof(policy));
 int bluetooth=0;
 PE_parse_boot_argn("bluetooth",&bluetooth,sizeof(bluetooth));
 if(lite) {
  for(const char *c=lite_jobs;*c;) {if((error=append_job(&c)))return error;}
  if(bluetooth!=1) {
   const char *c=lite_bluetooth_job;
   if((error=append_job(&c)))return error;
  }
 }
 for(const char *c=jobs;*c;) {if((error=append_job(&c)))return error;}
 strlcat(policy,policy_tail,sizeof(policy));
 const char *directory="/private/var/db/com.apple.xpc.launchd";
 const char *path="/private/var/db/com.apple.xpc.launchd/disabled.plist";
 if((error=copyout(directory,scratch,strlen(directory)+1)))goto done;
 struct mkdir_args md={.path=scratch,.mode=0755};
 error=mkdir(p,&md,&result);
 if(error && error!=EEXIST)goto done;
 if((error=copyout(path,scratch,strlen(path)+1)))goto done;
 // With persistent Data the previous boot's file is there: this policy is rewritten in place on every boot (it must follow the
 // boot arguments). Symlinks are still refused (O_NOFOLLOW) and the fstat check below insists on a root-owned regular file.
 struct open_args op={.path=scratch,.flags=O_WRONLY|O_CREAT|O_TRUNC|O_NOFOLLOW,.mode=0644};
 if((error=open(p,&op,&result)))goto done;
 fd=result;
 // The scratch page keeps the cache-mount environment slots at +0x400, so the policy (the lite list makes it longer than 0x200 bytes) goes
 // out in pieces through the 0x200 bytes at +0x200.
 for(size_t sent=0,total=strlen(policy);sent<total;) {
  size_t piece=total-sent<0x1f0?total-sent:0x1f0;
  if((error=copyout(policy+sent,scratch+0x200,piece)))goto done;
  struct write_args wr={.fd=fd,.cbuf=scratch+0x200,.nbyte=piece};
  user_ssize_t written=0;
  if((error=write(p,&wr,&written)))goto done;
  if(written!=(user_ssize_t)piece){error=EIO;goto done;}
  sent+=piece;
 }
 struct fchown_args owner={.fd=fd,.uid=0,.gid=0};
 if((error=fchown(p,&owner,&result)))goto done;
 struct fchmod_args mode={.fd=fd,.mode=0644};
 if((error=fchmod(p,&mode,&result)))goto done;
 struct fsync_args sync={.fd=fd};
 if((error=fsync(p,&sync,&result)))goto done;
 // Preserve the cache-mount environment slots at +0x400, +0x500, +0x600.
 struct fstat64_args sa={.fd=fd,.ub=scratch+0x800};struct stat64 st={0};
 if((error=sys_fstat64(p,&sa,&result)) || (error=copyin(sa.ub,&st,sizeof(st))))goto done;
 if(st.st_uid!=0 || st.st_gid!=0 || !S_ISREG(st.st_mode) || (st.st_mode&0777)!=0644 || st.st_size!=(off_t)(strlen(policy)))error=EINVAL;
 done:
 if(fd>=0){struct close_args cl={.fd=fd};int e=sys_close(p,&cl,&result);if(!error)error=e;}
 // A real empty migration marker selects the qualified modern override loader.
 if(!error) {
  const char *marker="/private/var/db/com.apple.xpc.launchd/disabled.migrated";
  error=copyout(marker,scratch,strlen(marker)+1);
  if(!error) {
   struct open_args mark={.path=scratch,.flags=O_WRONLY|O_CREAT|O_EXCL|O_NOFOLLOW,.mode=0644};
   error=open(p,&mark,&result);
   if(!error){struct close_args cl={.fd=result};error=sys_close(p,&cl,&result);}
   else if(error==EEXIST)error=0;
  }
 }
 sheng_watchdog_policy_status=error;
 if(lite && bluetooth==1 && !error)
  printf("[bluetooth launch] lite policy skips the automatic bluetoothd disable\n");
 printf("sheng bring-up watchdogd launch policy: %d (hardware watchdog not implemented)\n",error);
 return error;
}
