// SPDX-License-Identifier: MIT
// Observe real EL0 breakpoint state before exception delivery changes it.
// No allocation, process traversal, user-memory access or blocking in the trap.
#include <kern/task.h>
#include <kern/thread.h>
#include <arm/thread.h>
#include <kern/misc_protos.h>
#include <kdp/kdp_dyld.h>
#include <string.h>
#include <stddef.h>
#include <vm/vm_map.h>
#include <mach/arm/thread_status.h>
#include <arm64/proc_reg.h>
#include <vm/vm_shared_region.h>
#include <arm/cpuid.h>
extern int proc_selfpid(void);
extern void proc_selfname(char *, int);
extern kern_return_t task_set_state(task_t, int, thread_state_t, mach_msg_type_number_t);
extern kern_return_t task_get_state(task_t, int, thread_state_t, mach_msg_type_number_t *);

// PROBE4 (diagnostic): same sites as PROBE3, but the slide is read from the
// shared region (sr_slide) instead of the per-task cache
// (task_shared_region_slide). At the exec-signature install point the cache
// is still -1 (0xFFFFFFFF) on a fresh task — it is only filled by dyld's
// map_file, after exec — so PROBE3 programmed BVRs off by 0xFFFFFFFF and
// never trapped (installs=12, seq=0). sr_slide itself is set by the first
// dyld map_file (vm_shared_region.c) long before containermanagerd execs.
// audit: FEASIBILITY-2026-12-14.md §1 (R1).
//
// PROBE3 (diagnostic): hardware breakpoints on the CFDateFormatter init gates
// in containermanagerd. Install is keyed to the core's census hook point
// ("exec process signature enter", bsd/kern/kern_exec.c) through
// boot_progress_probe2_install below - before the main thread's first user
// instructions - and the task-wide debug template makes every thread,
// including threads created later, inherit them. The breakpoint hook
// emulates the branch at each site and resumes; a match is never delivered
// as an exception. Every hit is recorded in a 16-entry ring (registers only,
// snapshotted before emulation; the oldest entry is overwritten and installs
// never clear the ring); the user-memory reads happen later, outside the
// trap and outside the lock, on the exit path in probe3_collect().
/* Boot16: software BRK probes via cs_text_fixup (board.toml). HW-BP programming
 * (PROBE3/4/5) is dead on Kryo (Boot15: bcr0=1, seq=0); trap path identical via
 * handle_breakpoint -> boot_progress_user_breakpoint (sleh.c hook first).
 * Dispatch on BRK imm16 (esr & 0xFFFF), never on slide: patched .03 pages run
 * in EVERY process, so emulation is unconditional, recording name-gated. */
#define PROBE3_CPU_BREAKPOINTS 3
#define PROBE3_RING 16
#define BRK_E1 0x9001
#define BRK_E2 0x9002
#define BRK_WRAP 0x9003
#define BRK_CALL 0x9004
#define BRK_SP1 0x9010
#define BRK_SP2 0x9011
enum { P3_E1 = 0, P3_E2, P3_WRAP, P3_CALL, P3_SP1, P3_SP2, P3_SLOT_COUNT };
static const uint64_t probe3_site[P3_SLOT_COUNT] = {
 0x187f4d6c8ULL, /* E1: cbnz x0,#0x187f4d6f8 (x0 = conversion result) */
 0x187f4d824ULL, /* E2: b.gt #0x187f4e3f0 (taken iff x0==0 or (int32) w8 > 0) */
 0x187ecef98ULL, /* WRAP: cbnz x8,#0x187ecefa8 (x8 = [x19+0x10], x19 = formatter obj) */
 0x186fb38a4ULL, /* CALL: adrp x21,... (x0 = CFDateFormatterCreate return) */
 0x1a42144acULL, /* SP1: cbz x8,#0x1a42145b8 (x8=[x20+0x18], SpringBoard cache gate) */
 0x1a42144ecULL, /* SP2: tbz w24,#0,#0x1a42145c0 (w24=helper 0x1a4238360 return) */
};
struct probe3_hit {
 unsigned valid,collected,tag,seq;
 uint64_t pc_off,slide,lr_off,sp,fp,cpsr,x0,x8,x19,x20,x21,x22,x24;
 uint32_t err32;
 uint64_t obj10,obj58,slot;
 uint32_t insn;       /* live readback of patched word at this pc (collect time) */
 char locale[40];     /* E1/E2: ASCII at x19+0xc10 */
 uint16_t tzname[8];  /* E2: first UTF-16 units at x19+0x610 */
 int pid;
 char name[16];
};
static struct probe3_hit probe3_ring[PROBE3_RING];
static unsigned probe3_lock,probe3_installed,probe3_installs,probe3_seq,probe3_ring_next;
/* PROBE4: last install-time snapshot. rows() rebuilds probe3_log from the
 * ring on every call, so the falsification line must survive in its own
 * globals instead of inside probe3_log. */
static uint64_t probe4_stash_slide,probe4_stash_cache,probe4_stash_bvr0,probe4_stash_bcr0;
/* D-1: ground-truth register snapshot (hardware, not task template echo). */
static uint64_t probe5_hw_bcr,probe5_hw_bvr,probe5_hw_mdscr,probe5_hw_oslsr,probe5_hw_dfr0;
static unsigned probe5_hw_el,probe5_hw_valid;
static unsigned probe4_stash_pairs,probe4_stash_r1,probe4_stash_r2;
static char probe3_log[4096];
static const char *const probe3_tag[P3_SLOT_COUNT] = {"E1","E2","WRAP","CALL","SP1","SP2"};
/* PROBE4: the per-task slide cache is -1 at exec-signature install time
 * (see header comment). Read the region's own slide, set by the first
 * dyld map_file, which is valid by then. The per-task cache remains the
 * fallback for the (late) case where the region is not yet attached.
 * task->shared_region is read directly: vm_shared_region_get() would
 * retain the region on every call (and probe4_slide runs on every hit,
 * including trap context), leaking a reference each time. */
static uint64_t probe4_slide(void) {
 struct vm_shared_region *sr=current_task()->shared_region;
 if(sr && sr->sr_slide)return (uint64_t)sr->sr_slide;
 int32_t cached=(int32_t)current_task()->task_shared_region_slide;
 return cached>0?(uint64_t)(uint32_t)cached:0;
}
static unsigned probe4_pairs(void) {
 arm_debug_info_t *d=arm_debug_info();
 return d?d->num_breakpoint_pairs:0;
}
static void probe3_record(unsigned tag,arm_saved_state_t *state,uint64_t pc_off) {
 /* Boot16: patched .03 pages execute in all processes. Record only for
  * containermanagerd* (install-trigger name, BootProgress.c:971). name[16]
  * truncates both to "containermanager", so compare 15 chars. Emulation in
  * the caller stays unconditional. No user-memory access in trap context. */
 char pname[16];proc_selfname(pname,sizeof(pname));pname[sizeof(pname)-1]=0;
 if(tag==P3_SP1 || tag==P3_SP2) {
  if(strncmp(pname,"SpringBoard",11))return;
 } else if(strncmp(pname,"containermanagerd",15))return;
 struct probe3_hit snap={0};
 uint64_t slide=probe4_slide();
 snap.tag=tag;snap.pc_off=pc_off;snap.slide=slide;
 snap.lr_off=(uint64_t)get_saved_state_lr(state)-slide;
 snap.sp=(uint64_t)get_saved_state_sp(state);snap.fp=(uint64_t)get_saved_state_fp(state);
 snap.cpsr=(uint64_t)get_saved_state_cpsr(state);
 snap.x0=(uint64_t)get_saved_state_reg(state,0);snap.x8=(uint64_t)get_saved_state_reg(state,8);
 snap.x19=(uint64_t)get_saved_state_reg(state,19);snap.x21=(uint64_t)get_saved_state_reg(state,21);
 snap.x20=(uint64_t)get_saved_state_reg(state,20);snap.x22=(uint64_t)get_saved_state_reg(state,22);
 snap.x24=(uint64_t)get_saved_state_reg(state,24);
 snap.pid=proc_selfpid();proc_selfname(snap.name,sizeof(snap.name));
 snap.name[sizeof(snap.name)-1]=0;
 if(__atomic_exchange_n(&probe3_lock,1,__ATOMIC_ACQUIRE))return;
 snap.seq=++probe3_seq;
 struct probe3_hit *h=&probe3_ring[probe3_ring_next];
 *h=snap;h->valid=1;h->collected=0;
 probe3_ring_next=(probe3_ring_next+1)%PROBE3_RING;
 __atomic_store_n(&probe3_lock,0,__ATOMIC_RELEASE);
}
void boot_progress_probe2_install(void) {
 /* Boot16: keep counters/snapshot point, stop programming HW BPs. BRKs are
  * already live in text (applied at page-in by cs_text_fixup_page); nothing
  * to install per-process. Boot15 HW path below is dead (return keeps it
  * compiled but unreachable; delete in cleanup once Boot16 confirms). */
 __atomic_fetch_add(&probe3_installs,1,__ATOMIC_RELAXED);
 __atomic_store_n(&probe3_installed,1,__ATOMIC_RELAXED);
 probe4_stash_slide=probe4_slide();probe4_stash_pairs=probe4_pairs();
 probe4_stash_r1=0;probe4_stash_r2=0;probe4_stash_bvr0=0;probe4_stash_bcr0=0;
 probe4_stash_cache=(uint64_t)current_task()->task_shared_region_slide;
 return;
 /* PROBE4: sr_slide, not the per-task cache (still -1 at this hook). */
 uint64_t slide=probe4_slide();
 if(!slide)return;
 arm_debug_state64_t want={0};
 for(unsigned i=0;i<16;++i) {want.bcr[i]=ARM_DBGBCR_TYPE_IVA|ARM_DBG_CR_LINKED_UNLINKED;want.wcr[i]=ARM_DBG_CR_LINKED_UNLINKED;}
 for(unsigned i=0;i<PROBE3_CPU_BREAKPOINTS;++i) {
  /* D-1 fix: BAS=0b1111 (0x1E0). Without BAS hardware BCR=0x5 (BAS=0 RESERVED);
   * Kryo treats it as disabled, hence seq=0 in Boot 1/2. With BAS: 0x1E5. */
   want.bvr[i]=slide+probe3_site[i];want.bcr[i]|=ARM_DBG_CR_ENABLE_ENABLE|ARM_DBG_CR_BYTE_ADDRESS_SELECT_MASK;
 }
 __atomic_fetch_add(&probe3_installs,1,__ATOMIC_RELAXED);
 kern_return_t r1=task_set_state(current_task(),ARM_DEBUG_STATE64,(thread_state_t)&want,ARM_DEBUG_STATE64_COUNT);
 kern_return_t r2=machine_thread_set_state(current_thread(),ARM_DEBUG_STATE64,(thread_state_t)&want,ARM_DEBUG_STATE64_COUNT);
 if(r1==KERN_SUCCESS || r2==KERN_SUCCESS) {
  __atomic_store_n(&probe3_installed,1,__ATOMIC_RELAXED);
 }
 /* The read-back below runs unconditionally, success or not.
  * PROBE4 one-boot falsification: pairs==0 means the SM8250 debug-id
   * (ID_AA64DFR0_EL1) reported no debug arch — HW BPs are dead on this
   * silicon, fall back to PF-time observation. Pairs>0 + valid slide +
   * seq>0 (P3 rows) confirms the slide=-1 diagnosis. */
  /* D-1: thread-state read-back (hardware path), not task template echo.
   * task_get_state returned the raw task template (Boot 1/2 bcr0=1 artefact);
   * machine_thread_get_state returns the masked thread copy (0x1E5 expected). */
  arm_debug_state64_t got={0};
  mach_msg_type_number_t got_count=ARM_DEBUG_STATE64_COUNT;
  kern_return_t r3=machine_thread_get_state(current_thread(),ARM_DEBUG_STATE64,(thread_state_t)&got,&got_count);
  probe4_stash_slide=probe4_slide();
  probe4_stash_pairs=probe4_pairs();
  probe4_stash_r1=(unsigned)r1;probe4_stash_r2=(unsigned)r2;
  probe4_stash_bvr0=r3==KERN_SUCCESS?(uint64_t)got.bvr[0]:0;
  probe4_stash_bcr0=r3==KERN_SUCCESS?(uint64_t)got.bcr[0]:0;
  probe4_stash_cache=(uint64_t)current_task()->task_shared_region_slide;
  /* D-1 ground truth: read the actual debug registers on this CPU.
   * machine_thread_set_state above programs hardware when thread==current;
   * if BCR reads back 0x1E5 + MDSCR.MDE=1 + OSLSR=0 + EL=1 and seq is still
   * 0, the remaining explanation is Kryo-specific (SW BRK path, §2d). */
  {
   uint64_t v_bcr=0,v_bvr=0,v_mdscr=0,v_oslsr=0,v_dfr0=0;
   uint32_t v_el=0;
   __asm__ volatile("mrs %0, DBGBCR0_EL1" : "=r"(v_bcr));
   __asm__ volatile("mrs %0, DBGBVR0_EL1" : "=r"(v_bvr));
   __asm__ volatile("mrs %0, MDSCR_EL1" : "=r"(v_mdscr));
   __asm__ volatile("mrs %0, OSLSR_EL1" : "=r"(v_oslsr));
   __asm__ volatile("mrs %0, ID_AA64DFR0_EL1" : "=r"(v_dfr0));
   v_el=(uint32_t)__builtin_arm_rsr64("CurrentEL");
   probe5_hw_bcr=v_bcr;probe5_hw_bvr=v_bvr;probe5_hw_mdscr=v_mdscr;
   probe5_hw_oslsr=v_oslsr;probe5_hw_dfr0=v_dfr0;probe5_hw_el=v_el;
   probe5_hw_valid=1;
  }
}
static void probe3_collect(void) {
 int self=proc_selfpid();
 for(unsigned i=0;i<PROBE3_RING;++i) {
  uint64_t x19=0,x20=0,x21=0,slide=0,pc=0;unsigned seq=0,tag=0;int hit_pid=0;unsigned valid=0,collected=0;
  if(__atomic_exchange_n(&probe3_lock,1,__ATOMIC_ACQUIRE))return;
  valid=probe3_ring[i].valid;collected=probe3_ring[i].collected;hit_pid=probe3_ring[i].pid;
  seq=probe3_ring[i].seq;tag=probe3_ring[i].tag;
  x19=probe3_ring[i].x19;x20=probe3_ring[i].x20;x21=probe3_ring[i].x21;slide=probe3_ring[i].slide;
  pc=probe3_ring[i].slide+probe3_ring[i].pc_off;
  __atomic_store_n(&probe3_lock,0,__ATOMIC_RELEASE);
  /* Only entries of the current process: copyin reads the current task. */
  if(!valid || collected || hit_pid!=self)continue;
  uint32_t err32=0,insn=0;uint64_t obj10=0,obj58=0,slotv=0,tzobj=0;
  char locale[40]={0};uint16_t tzname[8]={0};
  /* Boot16 ground truth: live insn word at hit pc. BRK word is
   * 0xd4200000|(0x900n<<5); original branch here = fixup never fired
   * (Boot15 applied=0 anomaly made visible on-device). */
  (void)copyin((user_addr_t)pc,&insn,sizeof(insn));
  if(tag==P3_E2) {
   /* FIX (was fp+0xc garbage): ICU status at [x19+0xc] (str wzr,[x19,#0xc]
    * 0x187f4d7f8; ldr w8,[x19,#0xc] 0x187f4d818). x19=frame base at E1/E2. */
   (void)copyin((user_addr_t)(x19+0xc),&err32,sizeof(err32));
   (void)copyin((user_addr_t)(x19+0xc10),locale,sizeof(locale)-1);
   (void)copyin((user_addr_t)(x19+0x610),tzname,sizeof(tzname));
   /* x20 is self at E2: true tz object at [x20+0x58]. */
   (void)copyin((user_addr_t)(x20+0x58),&obj58,sizeof(obj58));
  } else if(tag==P3_E1) {
   /* x21 = self+0x58 (pre-indexed ldr 0x187f4d6b8): tz object is [x21]. */
   (void)copyin((user_addr_t)x21,&tzobj,sizeof(tzobj));obj58=tzobj;
   (void)copyin((user_addr_t)(x19+0xc10),locale,sizeof(locale)-1);
  } else if(tag==P3_SP1 || tag==P3_SP2) {
   /* SpringBoard cache gate: x20=self, path NSString* at [x20+0x18]
    * (x8 at SP1). Read outside trap (collect runs on exit path): try the
    * CFString (chars,len) pair at hdr[2..3] and swapped; keep bytes only
    * when they look like a printable absolute path. */
   uint64_t pathobj=0;uint64_t hdr[4]={0};
   (void)copyin((user_addr_t)(x20+0x18),&pathobj,sizeof(pathobj));
   if(pathobj && !copyin((user_addr_t)pathobj,hdr,sizeof(hdr))) {
    for(unsigned ci=0;ci<2 && !locale[0];++ci) {
     uint64_t sp=(ci==0)?hdr[2]:hdr[3];uint64_t ln=(ci==0)?hdr[3]:hdr[2];
     if(ln<4 || ln>512)continue;
     char tmp[40]={0};unsigned want=(ln<sizeof(tmp)-1)?(unsigned)ln:(sizeof(tmp)-1);
     if(copyin((user_addr_t)sp,tmp,want))continue;
     unsigned ok=(tmp[0]=='/');
     for(unsigned k=0;k<want && tmp[k];++k)if(tmp[k]<0x20 || tmp[k]>0x7e)ok=0;
     if(ok)memcpy(locale,tmp,want);
    }
   }
  }
  /* WRAP: x19 is formatter object; obj10 should match x8 there. At E1/E2
   * x19 is frame base, so obj10/obj58 from x19 are harmless; E2 obj58 was
   * already overwritten from [x20+0x58] above, E1 obj58 from [x21]. */
  (void)copyin((user_addr_t)(x19+0x10),&obj10,sizeof(obj10));
  if(tag==P3_WRAP || tag==P3_CALL)(void)copyin((user_addr_t)(x19+0x58),&obj58,sizeof(obj58));
  (void)copyin((user_addr_t)(slide+0x1e66e9320ULL),&slotv,sizeof(slotv));
  if(__atomic_exchange_n(&probe3_lock,1,__ATOMIC_ACQUIRE))return;
  for(unsigned j=0;j<PROBE3_RING;++j) {
   struct probe3_hit *h=&probe3_ring[j];
   if(h->valid && !h->collected && h->seq==seq && h->pid==self) {
    h->err32=err32;h->insn=insn;h->obj10=obj10;h->obj58=obj58;h->slot=slotv;
    memcpy(h->locale,locale,sizeof(locale));memcpy(h->tzname,tzname,sizeof(tzname));
    h->collected=1;break;
   }
  }
  __atomic_store_n(&probe3_lock,0,__ATOMIC_RELEASE);
 }
}
size_t boot_progress_probe2_rows(char *out,size_t cap) {
 if(!out || !cap)return 0;
 probe3_collect();
 if(__atomic_exchange_n(&probe3_lock,1,__ATOMIC_ACQUIRE))return 0;
 probe3_log[0]=0;
 unsigned long used=0;
 int r=snprintf(probe3_log+used,sizeof(probe3_log)-used,"P3 installs=%u installed=%u seq=%u\n",probe3_installs,probe3_installed,probe3_seq);
 /* PROBE4 falsification snapshot (last install): pairs==0 => debug-id dead,
  * HW BPs impossible on this silicon; slide!=cache(ffffffff) confirms the
  * -1 cache diagnosis; bvr0/bcr0 show the read-back registers. */
 r=snprintf(probe3_log+used,sizeof(probe3_log)-used,"P4 slide=%llx pairs=%u r1=%x r2=%x bvr0=%llx bcr0=%llx cache=%llx\n",
  (unsigned long long)probe4_stash_slide,(unsigned)probe4_stash_pairs,(unsigned)probe4_stash_r1,(unsigned)probe4_stash_r2,
  (unsigned long long)probe4_stash_bvr0,(unsigned long long)probe4_stash_bcr0,(unsigned long long)probe4_stash_cache);
 if(r>0)used=(unsigned long)r<sizeof(probe3_log)-used?used+(unsigned long)r:sizeof(probe3_log)-1;
 /* D-1: hardware ground truth (BCR/BVR/MDSCR/OSLSR/DFR0/EL). */
 if(probe5_hw_valid) {
  r=snprintf(probe3_log+used,sizeof(probe3_log)-used,"P5 hw=BCR%llx BVR%llx MDSCR%llx OSLSR%llx DFR0%llx EL%u\n",
   (unsigned long long)probe5_hw_bcr,(unsigned long long)probe5_hw_bvr,
   (unsigned long long)probe5_hw_mdscr,(unsigned long long)probe5_hw_oslsr,
   (unsigned long long)probe5_hw_dfr0,(unsigned)probe5_hw_el);
  if(r>0)used=(unsigned long)r<sizeof(probe3_log)-used?used+(unsigned long)r:sizeof(probe3_log)-1;
 }
 /* Newest first: the caller copies into a fixed buffer, so truncation drops
  * the oldest hits, never the latest. Ring seqs are the last PROBE3_RING hits. */
 for(unsigned done=0;done<PROBE3_RING && used<sizeof(probe3_log)-1;++done) {
  struct probe3_hit *h=0;
  if(probe3_seq<=done)break;
  unsigned want=probe3_seq-done;
  for(unsigned i=0;i<PROBE3_RING;++i)if(probe3_ring[i].valid && probe3_ring[i].seq==want) {h=&probe3_ring[i];break;}
  if(!h || h->tag>=P3_SLOT_COUNT)continue;
  r=snprintf(probe3_log+used,sizeof(probe3_log)-used,
   "P3 %s pid=%d name=%s pc=+%llx lr=+%llx x0=%llx x8=%llx x19=%llx x20=%llx x21=%llx x22=%llx x24=%llx err=%x obj10=%llx obj58=%llx slot=%llx insn=%x loc=%.24s tz=%04x%04x%04x%04x\n",
   probe3_tag[h->tag],h->pid,h->name,(unsigned long long)h->pc_off,(unsigned long long)h->lr_off,
   (unsigned long long)h->x0,(unsigned long long)h->x8,(unsigned long long)h->x19,
   (unsigned long long)h->x20,(unsigned long long)h->x21,(unsigned long long)h->x22,(unsigned long long)h->x24,
   h->err32,(unsigned long long)h->obj10,(unsigned long long)h->obj58,(unsigned long long)h->slot,
   h->insn,h->locale,h->tzname[0],h->tzname[1],h->tzname[2],h->tzname[3]);
  if(r<0)break;
  if((unsigned long)r>=sizeof(probe3_log)-used) {used=sizeof(probe3_log)-1;break;}
  used+=(unsigned long)r;
 }
 probe3_log[used]=0;
 unsigned long len=used;
 if(len>=cap)len=cap-1;
 memcpy(out,probe3_log,len);
 out[len]=0;
 __atomic_store_n(&probe3_lock,0,__ATOMIC_RELEASE);
 return len;
}

struct boot_fault_record {
 unsigned valid;
 int pid;
 char name[32];
 uint64_t pc,lr,sp,fp,esr,far,slide,x[29];
};
static struct boot_fault_record faults[8];
static unsigned fault_lock,fault_count;

static void capture_exception(void *saved,unsigned esr,uint64_t far) {
 arm_saved_state_t *state=saved;
 if(__atomic_exchange_n(&fault_lock,1,__ATOMIC_ACQUIRE))return;
 struct boot_fault_record *f=&faults[fault_count++%8];
 f->valid=0;f->pid=proc_selfpid();proc_selfname(f->name,sizeof(f->name));
 f->pc=(uint64_t)get_saved_state_pc(state);f->lr=(uint64_t)get_saved_state_lr(state);
 f->sp=(uint64_t)get_saved_state_sp(state);f->fp=(uint64_t)get_saved_state_fp(state);f->esr=esr;f->far=far;
 f->slide=probe4_slide();
 for(unsigned i=0;i<29;++i)f->x[i]=(uint64_t)get_saved_state_reg(state,i);
 f->valid=1;
 __atomic_store_n(&fault_lock,0,__ATOMIC_RELEASE);
}

int boot_progress_user_breakpoint(void *saved,unsigned esr) {
 arm_saved_state_t *state=saved;
 /* Boot16: dispatch on BRK imm16 first (ISS_BRK_COMMENT = esr & 0xFFFF).
  * Slide-free, process-independent: patched .03 pages run in every process,
  * so emulation is unconditional; probe3_record gates recording. Legacy
  * HW-BP pc/slide matching kept below only as fallback for non-Boot16 brks. */
 uint64_t pc=(uint64_t)get_saved_state_pc(state);
 unsigned imm=(unsigned)(esr & 0xFFFF);
 int32_t delta=4;unsigned tag=0;int known=1;
 uint64_t slide=probe4_slide();
 switch(imm) {
 case BRK_E1: /* cbnz x0,#0x187f4d6f8 at 0x187f4d6c8 */
  tag=P3_E1;if(get_saved_state_reg(state,0))delta=(int32_t)(0x187f4d6f8ULL-0x187f4d6c8ULL);break;
 case BRK_E2: /* b.gt #0x187f4e3f0 at 0x187f4d824; taken iff x0==0 or (int32)w8>0 (0xbcc) */
  tag=P3_E2;
  if(get_saved_state_reg(state,0)==0 || (int32_t)(uint32_t)get_saved_state_reg(state,8)>0)
   delta=(int32_t)(0x187f4e3f0ULL-0x187f4d824ULL);
  break;
 case BRK_WRAP: /* cbnz x8,#0x187ecefa8 at 0x187ecef98 */
  tag=P3_WRAP;if(get_saved_state_reg(state,8))delta=(int32_t)(0x187ecefa8ULL-0x187ecef98ULL);break;
 case BRK_CALL: /* adrp x21,#0x1f4857000 at 0x186fb38a4: EMULATE, do not skip.
   * Next insns add x21,x21,#0x6a4 / ldpsw [x21,#4] consume it. x0 = CF return. */
  tag=P3_CALL;
  set_user_saved_state_reg(state,21,(register_t)((pc & ~0xfffULL)+(0x6d8a4ULL<<12)));
  break;
 case BRK_SP1: /* cbz x8,#0x1a42145b8 at 0x1a42144ac (SpringBoard) */
  tag=P3_SP1;
  if(get_saved_state_reg(state,8)==0)delta=(int32_t)(0x1a42145b8ULL-0x1a42144acULL);
  break;
 case BRK_SP2: /* tbz w24,#0,#0x1a42145c0 at 0x1a42144ec (SpringBoard) */
  tag=P3_SP2;
  if((get_saved_state_reg(state,24)&1)==0)delta=(int32_t)(0x1a42145c0ULL-0x1a42144ecULL);
  break;
 default: known=0;break;
 }
 if(known) {
  uint64_t off=slide && pc>=slide ? pc-slide : probe3_site[tag];
  probe3_record(tag,state,off);
  add_user_saved_state_pc(state,delta);
  return 1;
 }
 /* Fallback: legacy HW-breakpoint match (pc-slide), Boot15 behaviour. */
 if(slide && pc>slide) {
  uint64_t off=pc-slide;unsigned slot=0;uint64_t target=0;int matched=1;
  if(off==0x187f4d6c8ULL) {slot=P3_E1; if(get_saved_state_reg(state,0)) target=0x187f4d6f8ULL;}
  else if(off==0x187f4d824ULL) {slot=P3_E2; uint64_t x0v=(uint64_t)get_saved_state_reg(state,0); uint32_t w8=(uint32_t)get_saved_state_reg(state,8); if(x0v==0 || (int32_t)w8>0) target=0x187f4e3f0ULL;}
  else if(off==0x187ecef98ULL) {slot=P3_WRAP; if(get_saved_state_reg(state,8)) target=0x187ecefa8ULL;}
  else if(off==0x186fb38a4ULL) {slot=P3_CALL; set_user_saved_state_reg(state,21,(register_t)((pc & ~0xfffULL)+(0x6d8a4ULL<<12)));}
  else matched=0;
  if(matched) {
   probe3_record(slot,state,off);
   if(target) add_user_saved_state_pc(state,(int)((slide+target)-pc));
   else add_user_saved_state_pc(state,4);
   return 1;
  }
 }
 capture_exception(saved,esr,0);
 return 0;
}
void boot_progress_user_abort(void *saved,unsigned esr,uint64_t far) {capture_exception(saved,esr,far);}
// No user memory access on the ordinary noncritical exit reporting path.
// A captured exception can have a handler; correlate only with a real exit.
void boot_progress_exit_fault(int pid,unsigned signal,char *out,unsigned long capacity) {
 struct boot_fault_record f={0};
 if(__atomic_exchange_n(&fault_lock,1,__ATOMIC_ACQUIRE))return;
 for(unsigned n=0;n<8 && n<fault_count;++n) {
  struct boot_fault_record *candidate=&faults[(fault_count-1-n)%8];
  if(candidate->valid && candidate->pid==pid){f=*candidate;break;}
 }
 __atomic_store_n(&fault_lock,0,__ATOMIC_RELEASE);
 // Signals without a recorded hardware exception (abort(), pthread_kill) take the registers the thread had when it entered the
 // kernel: the exiting thread is the one that died, as in a crash report on the console of other bring-ups.
 if(!f.valid && pid==proc_selfpid()) {
  arm_saved_state_t *state=find_user_regs(current_thread());
  if(state && is_saved_state64(state)) {
   f.valid=1;f.pid=pid;proc_selfname(f.name,sizeof(f.name));
   f.pc=(uint64_t)get_saved_state_pc(state);f.lr=(uint64_t)get_saved_state_lr(state);
   f.sp=(uint64_t)get_saved_state_sp(state);f.fp=(uint64_t)get_saved_state_fp(state);
   f.slide=probe4_slide();
  }
 }
 probe3_collect();
 if(!f.valid)return;
 unsigned long n=snprintf(out,capacity,"p%d %.20s sig%u PC%llx LR%llx E%llx F%llx +%llx bt",
  f.pid,f.name,signal,f.pc,f.lr,f.esr,f.far,f.slide);
 // CM-PROBE (diagnostic): CFDateFormatter validator fault in containermanagerd.
 // PC (slide-independent) 0x187ec227c `ldar x8,[x8]` with x0==NULL: record whether
 // ee54 saw a zero type-descriptor slot (a) or init failed (b).
 if(pid==proc_selfpid() && f.slide && f.pc>f.slide && (f.pc-f.slide)==0x187ec227cULL) {
  uint64_t slot=0,ctrl=0,desc[3]={0};uint64_t desc_addr=0;
  int e0=copyin((user_addr_t)(f.slide+0x1e66e9320ULL),&slot,sizeof(slot));
  int e2=copyin((user_addr_t)(f.slide+0x1e64bfe30ULL),&ctrl,sizeof(ctrl));
  int e1=-1;
  if(!e0 && slot){desc_addr=slot & 0x3ffffffffffULL;e1=copyin((user_addr_t)desc_addr,desc,sizeof(desc));}
  n+=snprintf(out+n,capacity-n," PF x0=%llx slot=%llx e0=%d desc=%llx,%llx,%llx e1=%d ctrl=%llx e2=%d",
   f.x[0],slot,e0,desc[0],desc[1],desc[2],e1,ctrl,e2);
 }
 if(f.valid && pid==proc_selfpid() && n+280<capacity) {
  uint64_t e1x0=0,e1tz=0,e2x0=0,wx8=0,wobj10=0,wobj58=0,callx0=0;
  uint32_t e2err=0,e1insn=0,e2insn=0,winsn=0,cinsn=0;char e2loc[40]={0};
  unsigned pins=0,pinst=0,pseq=0,ve1=0,ve2=0,vw=0,vc=0;
  if(!__atomic_exchange_n(&probe3_lock,1,__ATOMIC_ACQUIRE)) {
   pins=probe3_installs;pinst=probe3_installed;pseq=probe3_seq;
   /* Latest hit per tag for THIS pid: largest seq wins. insn readbacks are
    * on-device proof the fixups fired (or not); PF line survived Boot15. */
   unsigned best1=0,best2=0,bestw=0,bestc=0;
   for(unsigned i=0;i<PROBE3_RING;++i) {
    struct probe3_hit *h=&probe3_ring[i];
    if(!h->valid || h->pid!=pid)continue;
    if(h->tag==P3_E1 && h->seq>best1) {best1=h->seq;ve1=1;e1x0=h->x0;e1tz=h->obj58;e1insn=h->insn;}
    else if(h->tag==P3_E2 && h->seq>best2) {best2=h->seq;ve2=1;e2x0=h->x0;e2err=h->err32;e2insn=h->insn;memcpy(e2loc,h->locale,sizeof(e2loc));}
    else if(h->tag==P3_WRAP && h->seq>bestw) {bestw=h->seq;vw=1;wx8=h->x8;wobj10=h->obj10;wobj58=h->obj58;winsn=h->insn;}
    else if(h->tag==P3_CALL && h->seq>bestc) {bestc=h->seq;vc=1;callx0=h->x0;cinsn=h->insn;}
   }
   __atomic_store_n(&probe3_lock,0,__ATOMIC_RELEASE);
  }
  n+=snprintf(out+n,capacity-n," PF P3 vE1=%u/%d vE2=%u/%d vW=%u/%d vC=%u/%d seq=%u inst=%u/%u E1x0=%llx E1tz=%llx E2x0=%llx e2err=%x Wx8=%llx obj10=%llx obj58=%llx Cx0=%llx insnE1=%x E2=%x W=%x C=%x e2loc=%.20s",
   ve1,(int)ve1,ve2,(int)ve2,vw,(int)vw,vc,(int)vc,pseq,pins,pinst,(unsigned long long)e1x0,(unsigned long long)e1tz,(unsigned long long)e2x0,e2err,
   (unsigned long long)wx8,(unsigned long long)wobj10,(unsigned long long)wobj58,(unsigned long long)callx0,
   e1insn,e2insn,winsn,cinsn,e2loc);
 }
 if(pid==proc_selfpid()) {
  uint64_t frame=f.fp;
  for(unsigned depth=0;depth<12 && frame && !(frame&15) && n+16<capacity;++depth) {
   uint64_t pair[2];
   if(copyin(frame,pair,sizeof(pair)))break;
   n+=snprintf(out+n,capacity-n," %llx",pair[1]);
   if(pair[0]<=frame || pair[0]-frame>1048576)break;
   frame=pair[0];
  }
 }
}

// Called on the ordinary exit path before coredump/sync, never from panic or
// IRQ context. Only read user memory if the recorded process owns this task.
// Failure to copy is evidence, never a reason to suppress the original panic.
void boot_progress_critical_exit(int pid, char *out, unsigned long capacity) {
 struct boot_fault_record f={0};
 if(__atomic_exchange_n(&fault_lock,1,__ATOMIC_ACQUIRE))return;
 for(unsigned n=0;n<8 && n<fault_count;++n) {
  struct boot_fault_record *candidate=&faults[(fault_count-1-n)%8];
  if(candidate->valid && candidate->pid==pid){f=*candidate;break;}
 }
 __atomic_store_n(&fault_lock,0,__ATOMIC_RELEASE);
 unsigned long used=strlen(out);
 if(used>=capacity)return;
 if(!f.valid){snprintf(out+used,capacity-used,"\nEL0 breakpoint record unavailable");return;}
 uint32_t instruction=0;
 uint64_t frames[6]={0},frame=f.fp;
 char message[161]={0};unsigned long copied=0;
 int instruction_error=-1,message_error=-1,image_error=-1;unsigned depth=0;
 struct user64_dyld_all_image_infos info={0};
 struct user64_dyld_image_info image={0};char image_path[81]={0};
 if(pid==proc_selfpid()) {
  instruction_error=copyin(f.pc,&instruction,sizeof(instruction));
  image_error=copyin(task_get_all_image_info_addr(current_task()),&info,sizeof(info));
  /* Find the image whose __TEXT covers the faulting PC, not image 0: image 0 is the main
   * executable, and a crash inside a framework otherwise reports only that main binary. dyld
   * publishes one base per image and no size, so one pass records the lowest base above the PC
   * as its upper bound, and a second pass names the image at the highest base at or below it.
   * The count is bounded because a corrupt array must not walk user memory. */
  if(!image_error && info.infoArrayCount && info.infoArray) {
   uint32_t count=info.infoArrayCount>1024?1024:info.infoArrayCount;
   uint64_t best_base=0,best_limit=0;
   for(uint32_t k=0;k<count;++k) {
    struct user64_dyld_image_info candidate={0};
    if(copyin(info.infoArray+k,&candidate,sizeof(candidate)))continue;
    uint64_t base=candidate.imageLoadAddress;
    if(base<=f.pc && base>=best_base)best_base=base;
    if(base>f.pc && (best_limit==0 || base<best_limit))best_limit=base;
   }
   if(best_base) {
    for(uint32_t k=0;k<count;++k) {
     struct user64_dyld_image_info candidate={0};
     if(copyin(info.infoArray+k,&candidate,sizeof(candidate)))continue;
     if(candidate.imageLoadAddress==best_base) {
      image=candidate;
      if(!copyinstr(candidate.imageFilePath,image_path,sizeof(image_path),&copied))image_path[0]=0;
      break;
     }
    }
   }
   if(!image_path[0]) {
    image_error=copyin(info.infoArray,&image,sizeof(image));
    if(!image_error && copyinstr(image.imageFilePath,image_path,sizeof(image_path),&copied))image_path[0]=0;
   }
  }
  for(;depth<3 && frame && !(frame&15);++depth) {
   uint64_t pair[2];
   if(copyin(frame,pair,sizeof(pair)))break;
   frames[depth*2]=pair[0];frames[depth*2+1]=pair[1];
   if(pair[0]<=frame || pair[0]-frame>1048576){++depth;break;}
   frame=pair[0];
  }
  message_error=copyinstr(f.x[0],message,sizeof(message),&copied);
  if(message_error)message[0]=0;
  for(unsigned i=0;message[i];++i)if((unsigned char)message[i]<32 || (unsigned char)message[i]>126)message[i]='?';
 }
 snprintf(out+used,capacity-used,
  "\nEL0 %.31s PC=%llx LR=%llx SP=%llx FP=%llx ESR=%llx cache+=%llx"
  "\nINSN=%x err=%d x0=%llx x1=%llx x2=%llx x3=%llx"
  "\nx19=%llx x20=%llx x21=%llx x22=%llx x23=%llx"
  "\nframes=%u %llx/%llx %llx/%llx %llx/%llx"
  "\nx0str err=%d %.160s\nimage=%llx off=%llx err=%d %.80s",
  f.name,f.pc,f.lr,f.sp,f.fp,f.esr,f.slide,instruction,instruction_error,
  f.x[0],f.x[1],f.x[2],f.x[3],f.x[19],f.x[20],f.x[21],f.x[22],f.x[23],
  depth,frames[0],frames[1],frames[2],frames[3],frames[4],frames[5],message_error,message,image.imageLoadAddress,image.imageLoadAddress&&f.pc>=image.imageLoadAddress?f.pc-image.imageLoadAddress:0,image_error,image_path);
}

// REASON-SCAN (kernel-only; excluded from the host formatting test)
// An aborting process that died of an uncaught exception holds the exception text in its malloc heap ("*** Terminating app due
// to uncaught exception 'X', reason: 'Y'"); the abort itself carries nothing. Scan the writable malloc regions of the exiting
// process (the calling thread owns the map) for the printable run that holds it, as the ios-sweet crash log does.
#define REASON_CHUNK 65536
static char reason_chunk[REASON_CHUNK+1];
static volatile int reason_busy;
// The throw site: the Metal plugin's uncaught-exception handler (drivers/AdrenoMetal/ExceptionDiag.h) leaves "SHENGTHROW <name> | <reason> | <return
// addresses>" in the malloc heap before the process aborts. The abort itself loses the frames between the dispatch callout and the throw, so this is
// where the exception came from. Filled by the same scan; BootProgress.c reads it right after.
char boot_progress_throw_text[330];
void boot_progress_exit_reason(int pid,unsigned signal,char *out,unsigned long capacity) {
 if(!capacity)return;
 out[0]=0;
 if(signal!=6 || pid!=proc_selfpid() || __atomic_exchange_n(&reason_busy,1,__ATOMIC_ACQUIRE))return;
 vm_map_t map=current_map();
 vm_map_offset_t addr=0;uint64_t scanned=0;int best=0;
 int thrown=0;
 while(scanned<(160ull<<20) && (best<2 || !thrown)) {
  vm_map_size_t size=0;natural_t depth=0;vm_region_submap_info_data_64_t info;
  mach_msg_type_number_t count=VM_REGION_SUBMAP_INFO_V2_COUNT_64;
  if(vm_map_region_recurse_64(map,&addr,&size,&depth,(vm_region_submap_info_64_t)&info,&count)!=KERN_SUCCESS)break;
  vm_map_offset_t base=addr;addr+=size;
  if(info.is_submap || (info.protection&(VM_PROT_READ|VM_PROT_WRITE))!=(VM_PROT_READ|VM_PROT_WRITE) ||
     info.user_tag<1 || info.user_tag>11)continue;
  for(vm_map_offset_t off=0;off<size && (best<2 || !thrown);off+=REASON_CHUNK) {
   unsigned long len=(size-off)<REASON_CHUNK?(unsigned long)(size-off):REASON_CHUNK;
   if(copyin((user_addr_t)(base+off),reason_chunk,len))continue;
   scanned+=len;
   unsigned long start=0;
   for(unsigned long i=0;i<=len;++i) {
    int ok=i<len && (unsigned char)reason_chunk[i]>=0x20 && (unsigned char)reason_chunk[i]<0x7f;
    if(ok)continue;
    unsigned long run=i-start;
    if(run>=24) {
     // Rank 2: the full uncaught-exception line; rank 1: any run with a reason clause.
     char saved=reason_chunk[i];reason_chunk[i]=0;
     if(!thrown && run>=32 && !strncmp(reason_chunk+start,"SHENGTHROW ",11)) {
      unsigned long m=run<sizeof boot_progress_throw_text-1?run:sizeof boot_progress_throw_text-1;
      memcpy(boot_progress_throw_text,reason_chunk+start,m);boot_progress_throw_text[m]=0;thrown=1;
     }
     int rank=strnstr(reason_chunk+start,"uncaught exception",run)?2:strnstr(reason_chunk+start,"reason: ",run)?1:0;
     if(rank>best) {
      unsigned long m=run<capacity-1?run:capacity-1;
      memcpy(out,reason_chunk+start,m);out[m]=0;best=rank;
     }
     reason_chunk[i]=saved;
     if(best>=2 && thrown)break;
    }
    start=i+1;
   }
  }
 }
 __atomic_store_n(&reason_busy,0,__ATOMIC_RELEASE);
}
