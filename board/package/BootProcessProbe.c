// SPDX-License-Identifier: BSD-2-Clause-Patent
// Process traversal can wait in proc_iterate despite the bounded thread scan.
// Run capture only in its separate worker. The display takes a nonblocking copy
// of the last complete result; never expose an in-progress row to the renderer.
#include <kern/task.h>
#include <kern/thread.h>
#include <kern/simple_lock.h>
#include <machine/machine_routines.h>
#include <arm/thread.h>
#include <string.h>
#include <pexpert/pexpert.h>
#include "QcomMacosSignIn.h"
#include <kern/misc_protos.h>
// Exact private process ABI from this source revision's proc.h/proc_internal.h.
// Do not mix BSD and Mach-private header type universes in one translation unit.
struct proc;typedef struct proc *proc_t;
char *proc_best_name(proc_t);
int proc_pid(proc_t);
task_t proc_task(proc_t);
void proc_iterate(unsigned,int (*)(proc_t,void *),void *,int (*)(proc_t,void *),void *);
#define PROC_RETURNED 0
#define PROC_ALLPROCLIST (1U<<0)
#define PROC_NOWAITTRANS (1U<<2)

// Read task ledgers while proc_iterate holds the process reference. Sampling
// runs in the probe thread, never in a display, UART or storage callback.
extern uint32_t vm_compressor_pages_compressed(void);
extern uint32_t vm_compressor_pool_size(void);
extern uint32_t c_segment_pages_compressed_limit;
struct qcom_macos_footprints {
    uint64_t ws, setup, chooser, workers, largest;
    unsigned count, largest_pid, tasks, sample;
};
static struct qcom_macos_footprints footprints;
static unsigned footprint_lock;

static int qcom_macos_account_task(proc_t proc, void *context) {
    struct qcom_macos_footprints *sample = context;
    task_t task = proc_task(proc);
    if (!task || proc_pid(proc) <= 0) return PROC_RETURNED;
    const char *name = proc_best_name(proc);
    uint64_t size = get_task_phys_footprint(task);
    ++sample->tasks;
    if (size > sample->largest) {
        sample->largest = size;
        sample->largest_pid = (unsigned)proc_pid(proc);
    }
    if (!strcmp(name, "QcomMacosRender")) {
        sample->workers += size;
        ++sample->count;
    } else if (!strcmp(name, "WindowServer")) {
        sample->ws += size;
    } else if (!strcmp(name, "Setup Assistant")) {
        sample->setup += size;
    } else if (!strcmp(name, "Language Chooser")) {
        sample->chooser += size;
    }
    return PROC_RETURNED;
}

void qcom_macos_footprint_capture(void) {
    struct qcom_macos_footprints sample = {0};
    proc_iterate(PROC_ALLPROCLIST | PROC_NOWAITTRANS, qcom_macos_account_task, &sample, NULL, NULL);
    if (__atomic_exchange_n(&footprint_lock, 1, __ATOMIC_ACQUIRE)) return;
    sample.sample = footprints.sample + 1;
    footprints = sample;
    __atomic_store_n(&footprint_lock, 0, __ATOMIC_RELEASE);
}

unsigned qcom_macos_footprint_status(char *row, unsigned cap) {
    if (__atomic_exchange_n(&footprint_lock, 1, __ATOMIC_ACQUIRE)) return 0;
    struct qcom_macos_footprints sample = footprints;
    __atomic_store_n(&footprint_lock, 0, __ATOMIC_RELEASE);
    if (!sample.sample) return 0;
    return (unsigned)snprintf(row, cap,
        "pass=%u tasks=%u top=%u topmb=%u wsmb=%u setupmb=%u langmb=%u renderers=%u rendermb=%u"
        " pool=%u compressed=%u limit=%u",
        sample.sample, sample.tasks, sample.largest_pid, (unsigned)(sample.largest >> 20),
        (unsigned)(sample.ws >> 20), (unsigned)(sample.setup >> 20), (unsigned)(sample.chooser >> 20),
        sample.count, (unsigned)(sample.workers >> 20), vm_compressor_pool_size() / 64,
        vm_compressor_pages_compressed() / 64, c_segment_pages_compressed_limit / 64);
}

char boot_process_rows[10][120];
extern void boot_ui_trace_begin(void) __attribute__((weak_import));
extern void boot_ui_trace_task(task_t,unsigned,int,const char *,unsigned) __attribute__((weak_import));
extern void boot_ui_trace_publish(void) __attribute__((weak_import));
extern int boot_ui_trace_role_peer(unsigned) __attribute__((weak_import));
extern int boot_ui_trace_network_peer(void) __attribute__((weak_import));

volatile unsigned boot_process_passes,boot_process_seen;
volatile unsigned boot_process_attempts,boot_process_busy;
static char capture_rows[10][120],published_rows[10][120];
static unsigned capture_seen,capture_passes,published_passes,published_seen,publish_lock;
static unsigned chrono_focus_initialized;
static char focus_name[32],focus2_name[32],focus3_name[32],focus4_name[32];
static unsigned trace_slot[10]={0,1,1};
static const char *targets[]={"launchd","backboardd","SpringBoard","PreBoard","runningboardd","lsd","keybagd","cfprefsd","containermanagerd","kernel_task"};
// boot-ui-follow=1: follow a wait chain by pid. follow_pid[0] is the process the SpringBoard slot sends to (traced in slot 4, role U),
// follow_pid[1] the one that process sends to (traced in slot 1, role B); 0 = nothing to follow.
static unsigned follow_enabled;
static int follow_pid[2];
static bool network_trace;
extern int qcom_macos_latest_login_pid(void);
static bool login_trace;
static int sampled_login_pid;
// SpringBoard and backboardd keep their own slots (2, 3) even when the chain leads to them.
static int followed_slot(proc_t p) {
 int pid=proc_pid(p);const char *name=proc_best_name(p);
 if(!strcmp(name,targets[2]) || !strcmp(name,targets[3]))return 10;
 if(follow_pid[0]>0 && pid==follow_pid[0])return 4;
 if(follow_pid[1]>0 && pid==follow_pid[1])return 1;
 return 10;
}
static int selected(proc_t p,void *arg) {
 if(arg)return proc_pid(p)==*(const int *)arg;
 const char *name=proc_best_name(p);
 if(network_trace && !strcmp(name,targets[3]))return 0;
 for(unsigned i=0;i<10;++i)if(!strcmp(name,targets[i]))return 1;
 return proc_pid(p)==0 || followed_slot(p)<10;
}
static int capture(proc_t p,void *arg) {
 const char *name=proc_best_name(p);unsigned index=10;
 for(unsigned i=0;i<10;++i)if(!strcmp(name,targets[i])){index=i;break;}
 if(proc_pid(p)==0)index=9;
 if(followed_slot(p)<10)index=followed_slot(p);
 // A slot the chain uses belongs to the followed process only (runningboardd/PreBoard would mix their threads into its trace).
 else if((index==4 && follow_pid[0]>0) || (index==1 && follow_pid[1]>0))index=10;
 if(index==10)return PROC_RETURNED;
 // Only sample the loginwindow seen at the start of this pass. Combining
 // two login sessions loses the association between a stack and its PID.
 if(login_trace && index==3 && proc_pid(p)!=sampled_login_pid)return PROC_RETURNED;
 // Recheck the name under the process reference. Only the directed pass owns T.
 if(arg) {
  if(index!=3 || proc_pid(p)!=*(const int *)arg)return PROC_RETURNED;
 } else if(network_trace && index==3)return PROC_RETURNED;
 task_t task=proc_task(p);
 if(!task || !task_lock_try(task)) {
  snprintf(capture_rows[index],120,"%.18s p%d task unavailable/busy",name,proc_pid(p));return PROC_RETURNED;
 }
 unsigned count=0,running=0,waiting=0,busy=0,state=0,sampled=0;int priority=0;
 uint64_t wait=0,continuation=0,userPC=0;
 thread_t thread;
 queue_iterate(&task->threads,thread,thread_t,task_threads){
  if(count++>=128)break;
  bool irq=ml_set_interrupts_enabled(false);
  if(!simple_lock_try(&thread->sched_lock,&thread_lck_grp)){++busy;ml_set_interrupts_enabled(irq);continue;}
  unsigned flags=(unsigned)thread->state;
  running+=(flags&TH_RUN)!=0;waiting+=(flags&TH_WAIT)!=0;
  bool take=count==1;
  if(index==9){char tn[64]={};thread_get_thread_name(thread,tn);take=!strcmp(tn,"VM_pageout_scan");}
  if(take){
   sampled=1;state=flags;priority=thread->sched_pri;wait=thread->wait_event;
   continuation=(uint64_t)thread->continuation;
   if(thread->machine.upcb)userPC=(uint64_t)get_saved_state_pc(thread->machine.upcb);
  }
  thread_unlock(thread);ml_set_interrupts_enabled(irq);
 }
 unsigned total=(unsigned)task->thread_count,slide=task->task_shared_region_slide;task_unlock(task);
 snprintf(capture_rows[index],120,"%.15s p%d n%u r%u w%u b%u t%u s%x/%d W%llx C%llx U%llx +%x",
  name,proc_pid(p),total,running,waiting,busy,sampled,state,priority,wait,continuation,userPC,slide);
 if(trace_slot[index] && boot_ui_trace_task)boot_ui_trace_task(task,index,proc_pid(p),name,slide);
 capture_seen=capture_seen+1;return PROC_RETURNED;
}
void boot_process_capture(int trace_activation) {
 // Exactly one capture worker. Refuse reentry without waiting or modifying its
 // partial results, including in host failure-injection checks.
 if(__atomic_exchange_n(&boot_process_busy,1,__ATOMIC_ACQUIRE))return;
 __atomic_fetch_add(&boot_process_attempts,1,__ATOMIC_RELAXED);
 if(!chrono_focus_initialized) {
  // The standard UI probe names iPadOS services. For an explicitly traced
  // Q8B setup volume use the macOS roles, including the names with spaces
  // that cannot be passed as a boot argument.
  unsigned trial = 0;
  const int persistent_login = qcom_macos_persistent_login();
  if (persistent_login || (PE_parse_boot_argn("q8b-ram", &trial, sizeof trial) && trial == 1)) {
   targets[1] = "Setup Assistant";
   targets[2] = "WindowServer";
   // An activation trial needs the registration caller and the crash in
   // the same boot. The explicit boot-ui-focus3 override below still wins.
   targets[3] = trace_activation ? "mdmclient" : "loginwindow";
   targets[4] = "Language Chooser";
   unsigned login = 0;
   if (persistent_login || (!trace_activation && PE_parse_boot_argn("q8b-login-trace", &login, sizeof login) && login == 1))
    targets[4] = "mbsystemadministration";
   // In accelerated trials the initial Metal call can block before any
   // Setup Assistant process exists. Sample it alongside WindowServer.
   unsigned gpu = 0;
   if (trial == 1 && PE_parse_boot_argn("q8b-gpu", &gpu, sizeof gpu) && (gpu == 3 || gpu == 4))
    targets[1] = "QcomMacosMetal";
   trace_slot[3] = trace_slot[4] = 1;
  }
  unsigned focus=0;PE_parse_boot_argn("boot-ui-chrono",&focus,sizeof(focus));
  if(focus==1){targets[1]="chronod";targets[3]="backboardd";}
  // boot-ui-focus=<process> replaces the sampled second slot; the chronod flag above stays as a fallback.
  if(PE_parse_boot_argn("boot-ui-focus",focus_name,sizeof(focus_name)) && focus_name[0]) {
   focus_name[sizeof(focus_name)-1]=0;targets[1]=focus_name;targets[3]="backboardd";
  }
  // boot-ui-focus2=<process> likewise replaces the third slot (normally SpringBoard, role S).
  if(PE_parse_boot_argn("boot-ui-focus2",focus2_name,sizeof(focus2_name)) && focus2_name[0]) {
   focus2_name[sizeof(focus2_name)-1]=0;targets[2]=focus2_name;
  }
  // boot-ui-focus3/4 add two more traced slots (replacing the PreBoard/runningboardd rows).
  if(PE_parse_boot_argn("boot-ui-focus3",focus3_name,sizeof(focus3_name)) && focus3_name[0]) {
   focus3_name[sizeof(focus3_name)-1]=0;targets[3]=focus3_name;trace_slot[3]=1;
  }
  if(PE_parse_boot_argn("boot-ui-focus4",focus4_name,sizeof(focus4_name)) && focus4_name[0]) {
   focus4_name[sizeof(focus4_name)-1]=0;targets[4]=focus4_name;trace_slot[4]=1;
  }
  PE_parse_boot_argn("boot-ui-follow",&follow_enabled,sizeof(follow_enabled));
  if(follow_enabled==1)trace_slot[4]=trace_slot[1]=1;
  network_trace=trial==1 && follow_enabled!=1 &&
                !strcmp(targets[1],"Setup Assistant") && !strcmp(targets[2],"WindowServer") &&
                !strcmp(targets[3],"mdmclient") && !strcmp(targets[4],"Language Chooser");
  login_trace=(trial==1 || persistent_login) && follow_enabled!=1 &&
              !strcmp(targets[3],"loginwindow") && !strcmp(targets[4],"mbsystemadministration");
  chrono_focus_initialized=1;
 }
 // The previous pass's traces name the next processes to follow (a busy trace keeps the previous choice).
 if(follow_enabled==1 && boot_ui_trace_role_peer) {
  int first=boot_ui_trace_role_peer(1),second=boot_ui_trace_role_peer(3);
  if(first>=0) {
   if(first!=follow_pid[0])second=0;   // slot 4's trace belongs to the previous choice
   follow_pid[0]=first;
   if(second>=0)follow_pid[1]=first>0 && second!=first?second:0;
  }
 }
 for(unsigned i=0;i<10;++i)snprintf(capture_rows[i],120,"%.17s: absent from this process pass",targets[i]);
 capture_seen=0;
 if(login_trace)sampled_login_pid=qcom_macos_latest_login_pid();
 if(boot_ui_trace_begin)boot_ui_trace_begin();
 // No waiting for exec/exit transitions; callouts run outside proc_list_lock.
 proc_iterate(PROC_ALLPROCLIST|PROC_NOWAITTRANS,capture,NULL,selected,NULL);
 // Resolve this pass's B/U waiters first, independent of process list order.
 if(network_trace && boot_ui_trace_network_peer) {
  int peer=boot_ui_trace_network_peer();
  if(peer>1)proc_iterate(PROC_ALLPROCLIST|PROC_NOWAITTRANS,capture,&peer,selected,&peer);
 }
 if(boot_ui_trace_publish)boot_ui_trace_publish();
 ++capture_passes;
 if(!__atomic_exchange_n(&publish_lock,1,__ATOMIC_ACQUIRE)) {
  memcpy(published_rows,capture_rows,sizeof(published_rows));
  published_passes=capture_passes;published_seen=capture_seen;
  __atomic_store_n(&publish_lock,0,__ATOMIC_RELEASE);
 }
 __atomic_store_n(&boot_process_busy,0,__ATOMIC_RELEASE);
}
void boot_process_snapshot(void) {
 // One reader: the diagnostic monitor. Never allocate, walk processes or wait
 // for the worker; leave the previous complete display snapshot if it is busy.
 if(__atomic_exchange_n(&publish_lock,1,__ATOMIC_ACQUIRE))return;
 memcpy(boot_process_rows,published_rows,sizeof(boot_process_rows));
 boot_process_passes=published_passes;boot_process_seen=published_seen;
 __atomic_store_n(&publish_lock,0,__ATOMIC_RELEASE);
}
