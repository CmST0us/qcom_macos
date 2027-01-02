"""Exercise both Q8B probe bodies with the pinned UniXNU host kernel stand-ins."""
import ast
from pathlib import Path
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[2]
PACKAGE = ROOT / "board/package"


def probe_source():
    # Read the fixture as data. The upstream script builds in its own checkout.
    fixture = ROOT / "third_party/UniXNU-sheng/scripts/check-boot-ui-trace.py"
    prefix = next(ast.literal_eval(node.value) for node in ast.parse(fixture.read_text()).body
                  if isinstance(node, ast.Assign) and isinstance(node.targets[0], ast.Name)
                  and node.targets[0].id == "prefix")
    prefix = prefix.replace("static uint64_t native_regs[17];", "")
    prefix = prefix.replace("struct saved {", "struct saved {uint64_t regs[17];")
    prefix = prefix.replace("struct thread {", "struct thread {void *continuation;")
    prefix = prefix.replace("struct task {", "struct task {unsigned task_shared_region_slide;")
    # Match Darwin's printf ABI in the probe after the host libc headers.
    if sys.platform == "linux":
        prefix = prefix.replace('#include "BootUiTraceCore.h"',
                                '#define uint64_t unsigned long long\n#include "BootUiTraceCore.h"')
    process = (PACKAGE / "BootProcessProbe.c").read_text()
    trace = (PACKAGE / "BootUiTraceProbe.c").read_text()
    return "\n".join((prefix, HOST, process[process.index("char boot_process_rows"):],
                      trace[trace.index("static struct bt_entry samples"):trace.index("// One kernel thread found")],
                      CASES))


HOST = r"""
#ifdef __APPLE__
#include <mach/message.h>
#else
#define MACH_RCV_MSG 2
#define MACH_RCV_SYNC_WAIT 0x4000
#define strlcpy(dst,src,size) snprintf(dst,size,"%s",src)
#endif
#define VM_KERNEL_UNSLIDE(x) (x)
#define VM_KERNEL_UNSLIDE_OR_PERM(x) (x)
#define PROC_ALLPROCLIST 1
#define PROC_NOWAITTRANS 4
#define PROC_RETURNED 0
#undef get_saved_state_reg
#define get_saved_state_reg(s,n) ((s)->regs[n])

struct proc {
    const char *name;
    int pid;
    struct task task;
    struct map map;
    struct space space;
    struct thread threads[3];
    struct saved states[3];
};
typedef struct proc *proc_t;
static struct proc setup, chooser, server, login, daemon, agent;
static proc_t list[] = {&agent, &server, &setup, &login, &chooser, &daemon};
static bool network, activation, login_trial, persistent;
static int latest_login_pid;
int qcom_macos_latest_login_pid(void) { return latest_login_pid; }
static int rename_pid, exited_pid;
static int PE_parse_boot_argn(const char *name, void *value, int size) {
    if (persistent) {
        if (!strcmp(name,"q8b-login-trace") || !strcmp(name,"data-persist")) *(unsigned *)value=2;
        else if (!strcmp(name,"data-fua")) *(unsigned *)value=1;
        else if (!strcmp(name,"autoreset")) *(unsigned *)value=1440;
        else return 0;
        return 1;
    }
    if (!strcmp(name,"q8b-ram")) { *(unsigned *)value=1; return 1; }
    if (login_trial && !strcmp(name,"q8b-login-trace")) { *(unsigned *)value=1; return 1; }
    if (network && !strcmp(name,"boot-ui-focus3")) {
        snprintf(value,size,"mdmclient");
        return 1;
    }
    return 0;
}
#include "QcomMacosSignIn.h"
static int proc_pid(proc_t p) { return p->pid; }
static const char *proc_best_name(proc_t p) { return p->name; }
static task_t proc_task(proc_t p) { return &p->task; }
static void thread_get_thread_name(thread_t t,char *name) { (void)t; name[0]=0; }
static void proc_iterate(unsigned flags, int (*visit)(proc_t,void *), void *arg,
                         int (*filter)(proc_t,void *), void *context) {
    assert(flags==5 && interrupts);
    for (unsigned i=0; i<sizeof list/sizeof list[0]; ++i) {
        proc_t p=list[i];
        if (arg && p->pid==exited_pid) continue;
        if (!filter(p,context)) continue;
        if (arg && p->pid==rename_pid) p->name="other";
        assert(visit(p,arg)==PROC_RETURNED);
    }
}
#define proc_name host_proc_name
static void host_proc_name(int pid,char *name,int size) {
    assert(interrupts);
    for (unsigned i=0; i<sizeof list/sizeof list[0]; ++i)
        if (list[i]->pid==pid) snprintf(name,size,"%s",list[i]->name);
}
// Each simulated port maps to its receiver PID. Keep the fixture's lock checks.
static int translate(ipc_space_t space,unsigned port,ipc_port_t *result) {
    space->port.pid=(int)port;
    return ipc_port_translate_send(space,0x1234,result);
}
#define ipc_port_translate_send translate
"""

CASES = r"""
static void init(proc_t p,const char *name,int pid,unsigned n) {
    p->name=name;
    p->pid=pid;
    p->task=(struct task){.threads=p->threads,.thread_count=n,.map=&p->map,.itk_space=&p->space};
    p->map.owner=p->space.owner=&p->task;
    for (unsigned i=0;i<n;++i) {
        p->states[i]=(struct saved){.valid=true,.pc=0x12340,.lr=0x23450};
        p->threads[i]=(struct thread){.state=TH_WAIT,.thread_id=pid*10+i,
            .machine.upcb=&p->states[i],.next=i+1<n?&p->threads[i+1]:NULL};
    }
}
static void wait_on(proc_t p,unsigned index,int peer,uint64_t options) {
    uint64_t *regs=p->states[index].regs;
    regs[16]=(uint64_t)-47;
    regs[1]=options;
    regs[3]=peer;
}
static void check(int expected) {
    boot_process_capture(activation);
    boot_process_snapshot();
    assert(interrupts && !boot_process_busy && !trace_lock);
    assert(published_pid[0]==747 && published_pid[1]==106 && published_pid[3]==324);
    assert(published_pid[2]==(unsigned)expected && published_main[2].pid==expected);
    unsigned total=0;
    for (unsigned i=0;i<published.count;++i)
        if (published.entries[i].role=='T') total+=published.entries[i].count;
    assert(total==(expected ? 2u : 0u));
    if (expected) {
        char head[48],rows[12][120];
        snprintf(head,sizeof head,"STKT p%d ",expected);
        assert(boot_ui_trace_role_rows(2,rows,12,2)>=6 && !strncmp(rows[0],head,strlen(head)));
        snprintf(head,sizeof head,"%s p%d ",network || activation ? "mdmclient" : "loginwindow",expected);
        assert(!strncmp(boot_process_rows[3],head,strlen(head)));
    }
    for (unsigned i=0;i<sizeof list/sizeof list[0];++i)
        assert(!list[i]->map.refs && !list[i]->space.refs && !list[i]->space.port.locked);
}
int main(void) {
    const uint64_t sync=0x40700420eULL;
    init(&setup,"Setup Assistant",747,3);
    init(&chooser,"Language Chooser",324,2);
    init(&server,"WindowServer",106,1);
    init(&login,"loginwindow",107,2);
    init(&daemon,"mdmclient",189,2);
    init(&agent,"mdmclient",781,2);
    wait_on(&setup,0,189,sync);
    wait_on(&chooser,0,781,sync);
    check(107);
    activation=true;
    chrono_focus_initialized=0;
    check(189);
    wait_on(&setup,0,0,0);
    check(781);
    wait_on(&setup,0,189,sync);
    activation=false;
    network=true;
    chrono_focus_initialized=0;
    check(189);
    assert(published_main[0].entry.peer_code==5);
    // Overlapping Setup lifetimes cannot share a single set of waiters.
    agent.name="Setup Assistant";
    check(0);
    agent.name="mdmclient";
    list[0]=&daemon; list[5]=&agent;
    check(189);
    setup.threads[0].sched_lock=true;
    wait_on(&setup,1,189,sync);
    check(781);
    setup.threads[0].sched_lock=false;
    wait_on(&setup,0,781,3);
    wait_on(&chooser,0,189,sync);
    check(781);
    assert(published_main[0].entry.peer_code==0);
    wait_on(&setup,0,106,sync);
    wait_on(&chooser,0,781,sync);
    check(781);
    wait_on(&chooser,0,0,0);
    check(189);
    wait_on(&setup,2,781,sync);
    check(0);
    wait_on(&setup,2,189,sync);
    check(189);
    wait_on(&setup,1,189,2);
    wait_on(&setup,2,189,1);
    check(0);
    wait_on(&chooser,1,189,sync);
    check(189);
    chooser.threads[1].state=TH_RUN|TH_WAIT;
    check(0);
    wait_on(&setup,0,189,sync);
    setup.space.fail=true;
    check(0);
    setup.space.fail=false;
    daemon.task.busy=true;
    check(0);
    daemon.task.busy=false;
    exited_pid=189;
    check(0);
    exited_pid=0;
    check(189);
    rename_pid=189;
    check(0);
    check(0);
    puts("PASS: Q8B network peer selection, isolated STKT groups, UI roles and stale peers");

    // User switching leaves the startup loginwindow alive alongside the new
    // one. Both list orders must select the PID reported by the UI monitor.
    network=false;
    login_trial=true;
    chrono_focus_initialized=0;
    init(&daemon,"mbsystemadministration",327,2);
    init(&agent,"loginwindow",1262,3);
    latest_login_pid=1262;
    for (unsigned pass=0;pass<4;++pass) {
        persistent=pass >= 2;
        chrono_focus_initialized=0;
        boot_process_capture(0);
        assert(published_main[2].pid==1262 && published_main[3].pid==327);
        unsigned threads=0;
        for (unsigned i=0;i<published.count;++i)
            if (published.entries[i].role=='T') threads+=published.entries[i].count;
        assert(threads==3);
        proc_t swap=list[3]; list[3]=list[5]; list[5]=swap;
    }
    latest_login_pid=0;
    boot_process_capture(0);
    assert(!published_main[2].pid && published_main[3].pid==327);
    latest_login_pid=327;
    boot_process_capture(0);
    assert(!published_main[2].pid && published_main[3].pid==327);
    latest_login_pid=107;
    boot_process_capture(0);
    assert(published_main[2].pid==107 && published_main[3].pid==327);
    puts("PASS: Q8B first-login service and overlapping loginwindow processes");
}
"""

if __name__ == "__main__":
    # The Linux SDK image ships clang without the compiler-rt sanitizers.
    sanitizers = ["-fsanitize=address,undefined", "-fno-sanitize-recover=all"] if sys.platform == "darwin" else []
    with tempfile.TemporaryDirectory(prefix="qcom-macos-network-trace-") as directory:
        binary = Path(directory) / "probe"
        subprocess.run(["clang", "-std=c11", "-O1", "-Wall", "-Wextra", "-Werror",
                        *sanitizers,
                        "-Wno-unused-function", "-Wno-unknown-attributes", "-pthread",
                        "-I", str(PACKAGE), "-x", "c", "-", "-o", str(binary)],
                       input=probe_source(), text=True, check=True)
        subprocess.run([str(binary)], check=True, timeout=15)
