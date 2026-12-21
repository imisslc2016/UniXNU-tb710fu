"""Exercise the exact Edge predicate from the device patch on a host compiler."""
from pathlib import Path
import subprocess
import tempfile

patch = Path(__file__).resolve().parents[2]/'patches/xnu/core/0027-tb710fu-foreground-prime-wake.patch'
added = '\n'.join(line[1:] for line in patch.read_text().splitlines() if line.startswith('+'))
function = added[added.index('static processor_t\ntb710fu_idle_peer'):].split('#endif',1)[0]
host = r'''
#include <stdbool.h>
#include <stdint.h>
#include <assert.h>
#define PROCESSOR_NULL ((processor_t)0)
#define bit_test(m,i) ((m) & (1ULL << (i)))
#define SCHED_CLUTCH_THREAD_PSET_BOUND(t) ((t)->bound)
enum { PROCESSOR_IDLE=0, PSET_AMP_P=1, SCHED_PREEMPT=4, SCHED_STIR_POT=16,
       SCHED_CSW=32, SCHED_REBALANCE=8, BASEPRI_RTQUEUES=97, BASEPRI_DEFAULT=31,
       TH_BUCKET_SHARE_FG=1, TH_BUCKET_SHARE_DF=3, TH_BUCKET_SHARE_UT=4, TH_MODE_TIMESHARE=3,
       TH_SFLAG_PROMOTE_REASON_MASK=1, TH_SFLAG_DEMOTED_MASK=2, TH_SFLAG_DEPRESSED_MASK=4 };
typedef uint32_t sched_options_t;
typedef struct { int pset_type; uint64_t cpu_state_map[2], recommended_bitmask,
    perfcontrol_cpu_preferred_bitmask, perfcontrol_cpu_migration_bitmask; } *processor_set_t;
typedef struct { processor_set_t processor_set; int cpu_id, state, is_recommended; } *processor_t;
typedef struct { processor_t last_processor, bound_processor; int th_sched_bucket, sched_mode, sched_pri, bound, sched_flags; } *thread_t;
int tb710fu_prime_wake = 1;
uint64_t tb710fu_prime_candidates, tb710fu_prime_fg_wakes;
'''
cases = r'''
int main(void) {
    __typeof__(*(processor_set_t)0) p = {PSET_AMP_P,{0x3e,0},0x3e,0x20,0};
    __typeof__(*(processor_t)0) h = {&p,2,PROCESSOR_IDLE,1};
    __typeof__(*(thread_t)0) t = {&h,0,TH_BUCKET_SHARE_FG,TH_MODE_TIMESHARE,47,0,0};
    unsigned flags = SCHED_PREEMPT;
    uint64_t fg=0;
    // The boot node contains only E. A previous A720 hint gets cleared
    // before Edge returns the selected performance set.
    processor_t hint=0;
#define TRY() tb710fu_idle_peer(&p,hint,&t,flags,&fg)
#define EXCLUDE(field,bad) do { __typeof__(field) old=(field); (field)=(bad); assert(!TRY()); (field)=old; } while (0)
    assert(!TRY() && fg==0x20 && tb710fu_prime_fg_wakes==1);
    fg=0;
    t.th_sched_bucket=TH_BUCKET_SHARE_DF;
    t.sched_pri=31;
    assert(TRY()==&h && !fg && tb710fu_prime_candidates==1);
    EXCLUDE(tb710fu_prime_wake,0);
    assert(tb710fu_prime_candidates==2);
    t.th_sched_bucket=TH_BUCKET_SHARE_UT;
    t.sched_pri=20;
    assert(TRY()==&h);
    EXCLUDE(hint,&h);
    EXCLUDE(flags,0); EXCLUDE(flags,flags|SCHED_CSW); EXCLUDE(flags,flags|SCHED_STIR_POT);
    EXCLUDE(flags,flags|SCHED_REBALANCE);
    EXCLUDE(t.last_processor,0); EXCLUDE(t.bound_processor,&h); EXCLUDE(t.bound,1);
    EXCLUDE(t.sched_pri,BASEPRI_RTQUEUES); EXCLUDE(t.sched_pri,32);
    EXCLUDE(t.th_sched_bucket,2); EXCLUDE(t.th_sched_bucket,5); EXCLUDE(t.sched_mode,0);
    EXCLUDE(t.sched_flags,1); EXCLUDE(t.sched_flags,2); EXCLUDE(t.sched_flags,4);
    EXCLUDE(p.pset_type,0); EXCLUDE(p.recommended_bitmask,0x1e); EXCLUDE(p.cpu_state_map[0],0x1e);
    EXCLUDE(p.cpu_state_map[0],0x3a); EXCLUDE(p.recommended_bitmask,0x3a);
    EXCLUDE(p.perfcontrol_cpu_preferred_bitmask,0); EXCLUDE(p.perfcontrol_cpu_preferred_bitmask,0x24);
    EXCLUDE(p.perfcontrol_cpu_migration_bitmask,0x04); EXCLUDE(h.processor_set,0);
    EXCLUDE(h.cpu_id,5); EXCLUDE(h.state,1); EXCLUDE(h.is_recommended,0);
    assert(TRY()==&h && tb710fu_prime_candidates==4);
}
'''
with tempfile.TemporaryDirectory() as root:
    exe = Path(root)/'wake'
    subprocess.run(['clang','-std=c11','-Wall','-Wextra','-Werror','-fsanitize=address,undefined',
                    '-x','c','-','-o',exe], input=host+function+cases, text=True, check=True)
    subprocess.run([exe],check=True)
print('PASS Edge null hint, foreground selection and DF/UT locality')
