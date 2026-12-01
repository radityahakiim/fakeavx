// SPDX-License-Identifier: GPL-2.0
/*
 * fakeavx - AVX/AVX2/POPCNT for CPUs without them, by translating to SSE4.1.
 *
 * An unsupported instruction raises #UD. We hook the die notifier chain,
 * translate the instruction once into SSE-only code placed in a per-process
 * code cache, and resume the task there. Where possible the original
 * instruction is then overwritten with a jump to the translation, so it never
 * traps again.
 *
 * The kernel never executes or emulates guest SIMD code and never touches
 * user FPU state: it only decodes, emits code and redirects the task.
 */
#define pr_fmt(fmt) "fakeavx: " fmt

#include <linux/module.h>
#include <linux/kdebug.h>
#include <linux/notifier.h>
#include <linux/mm.h>
#include <linux/mman.h>
#include <linux/sched.h>
#include <linux/sched/mm.h>
#include <linux/sched/signal.h>
#include <linux/uaccess.h>
#include <linux/xarray.h>
#include <linux/mmu_notifier.h>
#include <linux/hashtable.h>
#include <linux/kprobes.h>
#include <linux/kthread.h>
#include <linux/slab.h>
#include <linux/mutex.h>
#include <linux/ptrace.h>
#include <linux/smp.h>
#include <linux/workqueue.h>
#include <linux/delay.h>
#include <linux/uprobes.h>
#include <linux/namei.h>
#include <linux/fs.h>
#include <linux/elf.h>
#include <linux/proc_fs.h>
#include <linux/seq_file.h>
#include <linux/file.h>
#include <linux/llist.h>
#include <asm/trapnr.h>
#include <asm/cpufeature.h>
#include <asm/processor-flags.h>

#include "compat.h"
#include "../core/fakeavx.h"
#include "../helpers/blob.h"

#define FA_REGION_SIZE	(4UL << 20)
#define FA_NEAR		0x7f000000L		/* rel32 reach, with margin */
#define FA_POOL_BLOCKS	64
#define FA_POOL_LOW	32
#define FA_MAX_REGIONS	2048
#define FA_BODY_MAX	16384			/* translated code of one region */

static int policy = 1;
module_param(policy, int, 0644);
MODULE_PARM_DESC(policy, "1: every process, unless it has FAKEAVX=0 in its environment (default); 0: only processes with FAKEAVX=1");

static bool autocpuid = true;
module_param(autocpuid, bool, 0644);
MODULE_PARM_DESC(autocpuid, "find the cpuid instructions of a binary by itself the first time it hits an unsupported instruction (default on)");

static bool no_sse41;	/* host has SSSE3 but not SSE4.1 */

static bool patch = true;
module_param(patch, bool, 0644);
MODULE_PARM_DESC(patch, "overwrite translated instructions with a jump so they stop trapping (default on)");

static bool divert = true;
module_param(divert, bool, 0644);
MODULE_PARM_DESC(divert, "patch the instruction before one that cannot be patched itself, if it keeps trapping (default on)");

static bool warm = true;
module_param(warm, bool, 0644);
MODULE_PARM_DESC(warm, "translate a file's known sites all at once at its first trap in a process (default on)");

static bool retarget = true;
module_param(retarget, bool, 0644);
MODULE_PARM_DESC(retarget, "make region exits to an AVX instruction that keeps trapping jump to its translation (default on)");

static bool lazy = true;
module_param(lazy, bool, 0644);
MODULE_PARM_DESC(lazy, "give the other AVX instructions of a region an entry only once they are "
		 "entered directly (default on)");

static bool force;
module_param(force, bool, 0444);
MODULE_PARM_DESC(force, "load even if the CPU already supports AVX (for testing only)");

static unsigned long stat_fast, stat_slow, stat_translated, stat_patched, stat_patched_short,
	stat_patched_int, stat_regions, stat_regions_borrowing, stat_unsupported,
	stat_short_refused, stat_unpatched, stat_diverted, stat_evicted, stat_evicted_int,
	stat_evict_traps, stat_evict_undone, stat_lazy, stat_retargeted, stat_prethreads,
	stat_unmapped, stat_reclaimed;
module_param(stat_fast, ulong, 0444);
module_param(stat_unmapped, ulong, 0444);
module_param(stat_reclaimed, ulong, 0444);
module_param(stat_prethreads, ulong, 0444);
module_param(stat_retargeted, ulong, 0444);
module_param(stat_lazy, ulong, 0444);
module_param(stat_slow, ulong, 0444);
module_param(stat_translated, ulong, 0444);
module_param(stat_patched, ulong, 0444);
module_param(stat_patched_short, ulong, 0444);
module_param(stat_patched_int, ulong, 0444);
module_param(stat_regions, ulong, 0444);
module_param(stat_regions_borrowing, ulong, 0444);
module_param(stat_unsupported, ulong, 0444);
module_param(stat_short_refused, ulong, 0444);
module_param(stat_unpatched, ulong, 0444);
module_param(stat_diverted, ulong, 0444);

/*
 * Where first executions spend their time (nanoseconds, summed): the whole
 * slow path, building translations, mapping code cache, writing guest and
 * cache memory, the serializing IPIs between patch steps, and looking for
 * cpuid instructions in a newly seen file.
 */
static unsigned long stat_ns_slow, stat_ns_build, stat_ns_map, stat_ns_poke, stat_ns_sync,
	stat_syncs, stat_pokes, stat_syncs_skipped, stat_ns_warm, stat_warmed, stat_warm_stale,
	stat_ns_scan;
module_param(stat_ns_scan, ulong, 0444);
module_param(stat_syncs_skipped, ulong, 0444);
module_param(stat_ns_warm, ulong, 0444);
module_param(stat_warmed, ulong, 0444);
module_param(stat_warm_stale, ulong, 0444);
module_param(stat_ns_slow, ulong, 0444);
module_param(stat_ns_build, ulong, 0444);
module_param(stat_ns_map, ulong, 0444);
module_param(stat_ns_poke, ulong, 0444);
module_param(stat_ns_sync, ulong, 0444);
module_param(stat_syncs, ulong, 0444);
module_param(stat_pokes, ulong, 0444);
module_param(stat_evicted, ulong, 0444);
module_param(stat_evicted_int, ulong, 0444);
module_param(stat_evict_traps, ulong, 0444);
module_param(stat_evict_undone, ulong, 0444);

static bool evict = true;
module_param(evict, bool, 0644);
MODULE_PARM_DESC(evict, "patch short instructions by rewriting the first byte(s) of the next one "
		 "when their own jump window is unusable (default on)");

struct fa_body;
struct fa_region;

/* One translated guest instruction. stub == 0: known to be unsupported. */
struct fa_tr {
	u64 stub;
	u8 len;
	u8 bytes[15];		/* what guest memory holds at this address */
	u8 dv_tried;		/* fa_divert() has been tried */
	u8 rt_done;		/* keeps trapping: region exits to it are aimed past it (fa_retarget()) */
	u8 evicted;		/* first byte(s) rewritten by eviction (fa_ev_window()): */
#define FA_EV_OURS	1	/*   an instruction of ours */
#define FA_EV_INT	2	/*   an integer instruction */
	u8 ev_undo;		/* undone when entered directly too often (fa_ev_undo()) */
	u64 ev_rec;		/* then: its struct fa_ev_rec in the code cache */
	u32 unp;		/* its entry in /proc/fakeavx/unpatched, if any */
	atomic_long_t hits;	/* traps since then */
	struct rcu_head rcu;
	/* what it holds in the code cache, given back when its code is unmapped */
	struct fa_body *body;	/* the region code its stub enters (a reference) */
	struct fa_region *own_r; /* its own entry stub (and eviction record), if any */
	unsigned long own;
	u32 own_len;
	struct fa_tr *rnext;	/* in fm->retired: an older record for the same address */
	struct llist_node dead;	/* unmapped: fa_reclaim() frees it */
};

/* Unpatched instructions that trap this often get fa_divert() tried. */
#define FA_DIVERT_HITS	16

struct fa_region {
	struct list_head list;
	unsigned long start, size, used;
	bool has_blob;
	struct list_head free;		/* struct fa_ext, in address order, below used */
	unsigned long free_bytes;
};

/* Space given back inside a cache region (fa_cache_free()). */
struct fa_ext {
	struct list_head list;
	unsigned long start, end;
};

/*
 * One region's translated code (fa_translate_region()). The records whose
 * stubs enter it and the region exits inside it hold references. When the
 * last one goes because its code was unmapped, the space goes back to the
 * code cache. When it goes otherwise (a record replaced while the code is
 * still mapped) a guest jump may still lead into it: it waits in
 * fm->orphans until then (JIT code: its space stays taken, as it always did).
 */
struct fa_body {
	struct fa_region *r;
	unsigned long start, len;
	unsigned long gip;		/* where the region is entered: its key in fm->orphans */
	int refs;
	bool single;			/* one instruction of JIT or writable code */
	struct fa_body *next;		/* fm->orphans */
	struct llist_node dead;
};

/* What happens to cache space when its last reference goes. */
enum { FA_KEEP, FA_RECLAIM, FA_TEARDOWN };

struct fa_pool {
	struct list_head list;
	unsigned long base;
	u64 free;
	pid_t owner[FA_POOL_BLOCKS];
};

struct fa_mm {
	struct hlist_node node;
	struct mm_struct *mm;
	struct mmu_notifier mn;
	unsigned long dead;
	bool enabled;
	u8 cpuid_mode;			/* 0: per binary, 1: never report AVX, 2: always */
	struct mutex lock;		/* translation, regions, patching */
	struct xarray tr;		/* guest rip -> struct fa_tr */
	struct xarray retired;		/* guest rip -> replaced struct fa_tr, until unmapped */
	struct xarray orphans;		/* guest rip -> struct fa_body nothing refers to */
	struct llist_head dead_tr, dead_ex, dead_body;	/* unmapped: see fa_reclaim() */
	struct fa_body *cur_body;	/* during fa_translate_region() */
	struct xarray exits;		/* AVX instruction -> struct fa_exit: region exits to it */
	unsigned long rt_avx[FA_RG_EXITS];	/* fa_exits_aim() -> fa_exits_note() */
	struct list_head regions;
	int nregions;
	spinlock_t pool_lock;
	struct list_head pools;
	int nfree;
	struct work_struct free_work;
	struct work_struct refill_work;
	unsigned long refill_pending;
	u8 *buf;			/* FA_BODY_MAX bytes */
	struct fa_rgn *rg;
	struct xarray warmed;		/* struct fa_file * -> files warmed up in this process */
	const u64 *warm_offs;		/* during fa_warm_up(): its sites (file offsets), ascending */
	int warm_n;
	unsigned long warm_base;	/* their file's load address */
};

static DEFINE_HASHTABLE(fa_mms, 8);
static DEFINE_SPINLOCK(fa_mms_lock);
static DEFINE_MUTEX(fa_create_lock);
static struct workqueue_struct *fa_wq;
static atomic_t fa_inflight;

static void fa_note_file(unsigned long ip, bool vex);

/* ------------------------------------------------------------------ */
/* user GS base                                                        */

static unsigned long fa_gs_read(void)
{
	unsigned long v;

	if (!boot_cpu_has(X86_FEATURE_FSGSBASE))
		return current->thread.gsbase;
	fa_rdmsrq(MSR_KERNEL_GS_BASE, v);
	return v;
}

static void fa_gs_write(unsigned long v)
{
	preempt_disable();
	current->thread.gsbase = v;
	fa_wrmsrq(MSR_KERNEL_GS_BASE, v);
	preempt_enable();
}

/* ------------------------------------------------------------------ */
/* per-mm context                                                      */

static struct fa_mm *fa_mm_find(struct mm_struct *mm)
{
	struct fa_mm *fm;

	hash_for_each_possible_rcu(fa_mms, fm, node, (unsigned long)mm)
		if (fm->mm == mm)
			return fm;
	return NULL;
}

/* A region exit to an AVX instruction: see fa_retarget(). */
struct fa_exit {
	struct fa_exit *next;
	unsigned long at;	/* its jmp rel32, in the code cache */
	unsigned long t;	/* where it jumps: the AVX instruction, or integer code that falls into it */
	struct fa_body *body;	/* the region code it is in (a reference) */
	struct llist_node dead;
};

static void fa_body_put(struct fa_mm *fm, struct fa_body *b, int mode);
static void fa_tr_put(struct fa_mm *fm, struct fa_tr *tr, int mode);

/*
 * Put item at the head of the chain at xa[idx], under the xarray's lock:
 * fa_mn_invalidate() may erase the chain at any time (xa_erase() takes the
 * same lock), and the item must then not end up linked to a chain that is
 * on its way to being freed. 0 or an error.
 */
#define fa_chain_push(xa, idx, item, link) ({				\
	int __err;							\
	xa_lock(xa);							\
	(item)->link = xa_load(xa, idx);				\
	__err = xa_err(__xa_store(xa, idx, item, GFP_ATOMIC));		\
	xa_unlock(xa);							\
	__err;								\
})

static void fa_exits_free(struct fa_mm *fm, struct fa_exit *e, int mode)
{
	struct fa_exit *nx;

	for (; e; e = nx) {
		nx = e->next;
		fa_body_put(fm, e->body, mode);
		kfree(e);
	}
}

static void fa_trs_free(struct fa_mm *fm, struct fa_tr *t, int mode)
{
	struct fa_tr *nx;

	for (; t; t = nx) {
		nx = t->rnext;
		fa_tr_put(fm, t, mode);
	}
}

static void fa_bodies_free(struct fa_body *b)
{
	struct fa_body *nx;

	for (; b; b = nx) {
		nx = b->next;
		kfree(b);
	}
}

static void fa_mm_free(struct fa_mm *fm)
{
	struct fa_region *r, *rn;
	struct fa_pool *p, *pn;
	struct fa_tr *tr;
	struct fa_exit *ex;
	unsigned long idx;

	struct fa_body *b;
	struct fa_ext *x, *xn;
	struct llist_node *n;

	cancel_work_sync(&fm->refill_work);
	mmu_notifier_unregister(&fm->mn, fm->mm);
	synchronize_rcu();
	/* the process is gone: only kernel memory to free (FA_TEARDOWN) */
	xa_for_each(&fm->orphans, idx, b)
		fa_bodies_free(b);
	xa_destroy(&fm->orphans);
	n = llist_del_all(&fm->dead_body);
	while (n) {
		b = llist_entry(n, struct fa_body, dead);
		n = n->next;
		fa_bodies_free(b);
	}
	xa_for_each(&fm->tr, idx, tr)
		fa_tr_put(fm, tr, FA_TEARDOWN);
	xa_destroy(&fm->tr);
	xa_for_each(&fm->retired, idx, tr)
		fa_trs_free(fm, tr, FA_TEARDOWN);
	xa_destroy(&fm->retired);
	n = llist_del_all(&fm->dead_tr);
	while (n) {
		tr = llist_entry(n, struct fa_tr, dead);
		n = n->next;
		fa_trs_free(fm, tr, FA_TEARDOWN);
	}
	xa_for_each(&fm->exits, idx, ex)
		fa_exits_free(fm, ex, FA_TEARDOWN);
	xa_destroy(&fm->exits);
	n = llist_del_all(&fm->dead_ex);
	while (n) {
		ex = llist_entry(n, struct fa_exit, dead);
		n = n->next;
		fa_exits_free(fm, ex, FA_TEARDOWN);
	}
	xa_destroy(&fm->warmed);
	list_for_each_entry_safe(r, rn, &fm->regions, list) {
		list_for_each_entry_safe(x, xn, &r->free, list)
			kfree(x);
		kfree(r);
	}
	list_for_each_entry_safe(p, pn, &fm->pools, list)
		kfree(p);
	kvfree(fm->buf);
	kvfree(fm->rg);
	kfree(fm);
}

static void fa_mm_free_work(struct work_struct *w)
{
	fa_mm_free(container_of(w, struct fa_mm, free_work));
}

static void fa_mn_release(struct mmu_notifier *mn, struct mm_struct *mm)
{
	struct fa_mm *fm = container_of(mn, struct fa_mm, mn);

	if (test_and_set_bit(0, &fm->dead))
		return;
	spin_lock(&fa_mms_lock);
	hash_del_rcu(&fm->node);
	spin_unlock(&fa_mms_lock);
	queue_work(fa_wq, &fm->free_work);
}

/*
 * Code is being unmapped (munmap, dlclose, a mapping replaced): forget what
 * was translated from it, so that nothing reaches those translations again,
 * not even the fast path when other code is mapped there later with the
 * same bytes at the same address. Called with mmap_lock held for writing,
 * so fm->lock (taken before mmap_lock elsewhere) is out of reach: the
 * records only leave the tables here, and fa_reclaim() frees them and their
 * code cache space at the next trap.
 */
static int fa_mn_invalidate(struct mmu_notifier *mn, const struct mmu_notifier_range *range)
{
	struct fa_mm *fm = container_of(mn, struct fa_mm, mn);
	unsigned long idx, last = range->end - 1;
	struct fa_tr *tr;
	struct fa_exit *ex;
	struct fa_body *b;

	if (range->event != MMU_NOTIFY_UNMAP || test_bit(0, &fm->dead))
		return 0;
	xa_for_each_range(&fm->tr, idx, tr, range->start, last) {
		tr = xa_erase(&fm->tr, idx);
		if (tr) {
			llist_add(&tr->dead, &fm->dead_tr);
			stat_unmapped++;
		}
	}
	xa_for_each_range(&fm->retired, idx, tr, range->start, last) {
		tr = xa_erase(&fm->retired, idx);
		if (tr)
			llist_add(&tr->dead, &fm->dead_tr);
	}
	xa_for_each_range(&fm->exits, idx, ex, range->start, last) {
		ex = xa_erase(&fm->exits, idx);
		if (ex)
			llist_add(&ex->dead, &fm->dead_ex);
	}
	xa_for_each_range(&fm->orphans, idx, b, range->start, last) {
		b = xa_erase(&fm->orphans, idx);
		if (b)
			llist_add(&b->dead, &fm->dead_body);
	}
	return 0;
}

static const struct mmu_notifier_ops fa_mn_ops = {
	.release = fa_mn_release,
	.invalidate_range_start = fa_mn_invalidate,
};

/*
 * What does the environment the process was exec'ed with say?
 *   FAKEAVX=0     -1  leave this process alone
 *   (nothing)      0  up to the module's policy
 *   FAKEAVX=1      1  handle it; CPUID reports AVX if the binary is known to use it
 *   FAKEAVX=sse4   2  handle it; CPUID never reports AVX
 *   FAKEAVX=avx2   3  handle it; CPUID always reports AVX and AVX2
 */
static int fa_env_opt_in(struct mm_struct *mm)
{
	static const struct { const char *s; int v; } modes[] = {
		{ "FAKEAVX=0", -1 }, { "FAKEAVX=1", 1 }, { "FAKEAVX=sse4", 2 }, { "FAKEAVX=avx2", 3 },
	};
	unsigned long start = READ_ONCE(mm->env_start), end = READ_ONCE(mm->env_end);
	int found = 0, k;
	size_t len, i;
	char *buf;

	if (end <= start)
		return 0;
	len = min_t(size_t, end - start, 256 * 1024);
	buf = kvmalloc(len + 1, GFP_KERNEL);
	if (!buf)
		return 0;
	len = access_process_vm(current, start, buf, len, 0);
	buf[len] = 0;
	for (i = 0; i < len && !found; i += strlen(buf + i) + 1)
		for (k = 0; k < ARRAY_SIZE(modes); k++)
			if (!strcmp(buf + i, modes[k].s))
				found = modes[k].v;
	kvfree(buf);
	return found;
}

static int fa_pool_grow(struct fa_mm *fm);
static void fa_setup_threads(struct fa_mm *fm);
static void fa_refill_work(struct work_struct *w);

static struct fa_mm *fa_mm_get(struct mm_struct *mm)
{
	struct fa_mm *fm;
	int i;

	rcu_read_lock();
	fm = fa_mm_find(mm);
	rcu_read_unlock();
	if (fm)
		return fm;

	mutex_lock(&fa_create_lock);
	rcu_read_lock();
	fm = fa_mm_find(mm);
	rcu_read_unlock();
	if (fm)
		goto out;
	fm = kzalloc(sizeof(*fm), GFP_KERNEL);
	if (!fm)
		goto out;
	fm->buf = kvmalloc(FA_BODY_MAX, GFP_KERNEL);
	fm->rg = kvzalloc(sizeof(*fm->rg), GFP_KERNEL);
	if (!fm->buf || !fm->rg) {
		kvfree(fm->buf);
		kvfree(fm->rg);
		kfree(fm);
		fm = NULL;
		goto out;
	}
	fm->mm = mm;
	mutex_init(&fm->lock);
	xa_init(&fm->tr);
	xa_init(&fm->retired);
	xa_init(&fm->orphans);
	xa_init(&fm->exits);
	xa_init(&fm->warmed);
	INIT_LIST_HEAD(&fm->regions);
	INIT_LIST_HEAD(&fm->pools);
	spin_lock_init(&fm->pool_lock);
	INIT_WORK(&fm->free_work, fa_mm_free_work);
	INIT_WORK(&fm->refill_work, fa_refill_work);
	i = fa_env_opt_in(mm);
	fm->enabled = i > 0 || (policy == 1 && i == 0);
	fm->cpuid_mode = i == 2 ? 1 : i == 3 ? 2 : 0;
	fm->mn.ops = &fa_mn_ops;
	if (mmu_notifier_register(&fm->mn, mm)) {
		kvfree(fm->buf);
		kvfree(fm->rg);
		kfree(fm);
		fm = NULL;
		goto out;
	}
	spin_lock(&fa_mms_lock);
	hash_add_rcu(fa_mms, &fm->node, (unsigned long)mm);
	spin_unlock(&fa_mms_lock);
	mutex_unlock(&fa_create_lock);
	/*
	 * Blocks for threads created from now on, which fa_new_task() hands out
	 * in atomic context and cannot allocate: without them, a thread created
	 * before the process's first trap (the fa_mm may come from a cpuid
	 * uprobe) got none.
	 */
	if (fm->enabled && current->mm == mm)
		fa_pool_grow(fm);
	/* after hash_add: a thread created from now on finds it in fa_new_task() */
	fa_setup_threads(fm);
	return fm;
out:
	mutex_unlock(&fa_create_lock);
	return fm;
}

/* ------------------------------------------------------------------ */
/* per-thread state blocks                                             */

/* current->mm must be fm->mm (or adopted through kthread_use_mm) */
static int fa_pool_grow(struct fa_mm *fm)
{
	struct fa_pool *p;
	unsigned long base;
	int i;

	p = kzalloc(sizeof(*p), GFP_KERNEL);
	if (!p)
		return -ENOMEM;
	base = vm_mmap(NULL, 0, FA_POOL_BLOCKS * FA_ST_SIZE, PROT_READ | PROT_WRITE,
		       MAP_PRIVATE | MAP_ANONYMOUS, 0);
	if (IS_ERR_VALUE(base)) {
		kfree(p);
		return (int)base;
	}
	for (i = 0; i < FA_POOL_BLOCKS; i++) {
		u64 hdr[2] = { base + i * FA_ST_SIZE, FA_MAGIC };

		if (copy_to_user((void __user *)(base + i * FA_ST_SIZE + FA_ST_SELF),
				 hdr, sizeof(hdr))) {
			vm_munmap(base, FA_POOL_BLOCKS * FA_ST_SIZE);
			kfree(p);
			return -EFAULT;
		}
	}
	p->base = base;
	p->free = ~0ULL;
	spin_lock_irq(&fm->pool_lock);
	list_add(&p->list, &fm->pools);
	fm->nfree += FA_POOL_BLOCKS;
	spin_unlock_irq(&fm->pool_lock);
	return 0;
}

/* atomic context safe */
static unsigned long fa_pool_take(struct fa_mm *fm, pid_t owner)
{
	struct fa_pool *p;
	unsigned long flags, blk = 0;

	spin_lock_irqsave(&fm->pool_lock, flags);
	list_for_each_entry(p, &fm->pools, list) {
		if (p->free) {
			int i = __ffs64(p->free);

			p->free &= ~(1ULL << i);
			p->owner[i] = owner;
			fm->nfree--;
			blk = p->base + i * FA_ST_SIZE;
			break;
		}
	}
	spin_unlock_irqrestore(&fm->pool_lock, flags);
	return blk;
}

static bool fa_pool_owns(struct fa_mm *fm, unsigned long gs, pid_t owner, bool release)
{
	struct fa_pool *p;
	unsigned long flags;
	bool ret = false;

	spin_lock_irqsave(&fm->pool_lock, flags);
	list_for_each_entry(p, &fm->pools, list) {
		if (gs >= p->base && gs < p->base + FA_POOL_BLOCKS * FA_ST_SIZE &&
		    !((gs - p->base) % FA_ST_SIZE)) {
			int i = (gs - p->base) / FA_ST_SIZE;

			ret = !(p->free & (1ULL << i));
			if (ret && release && p->owner[i] == owner) {
				p->free |= 1ULL << i;
				fm->nfree++;
			}
			break;
		}
	}
	spin_unlock_irqrestore(&fm->pool_lock, flags);
	return ret;
}

static void fa_refill_work(struct work_struct *w)
{
	struct fa_mm *fm = container_of(w, struct fa_mm, refill_work);

	if (!test_bit(0, &fm->dead) && mmget_not_zero(fm->mm)) {
		kthread_use_mm(fm->mm);
		if (fm->nfree < FA_POOL_LOW)
			fa_pool_grow(fm);
		kthread_unuse_mm(fm->mm);
		mmput(fm->mm);
	}
	clear_bit(0, &fm->refill_pending);
}

/* Make sure the current thread has a state block behind %gs. */
static bool fa_thread_setup(struct fa_mm *fm)
{
	unsigned long gs = fa_gs_read();
	u64 hdr[2];

	if (fm->nfree < FA_POOL_LOW)
		fa_pool_grow(fm);
	if (gs) {
		if (fa_pool_owns(fm, gs, 0, false)) {
			/*
			 * fa_setup_threads() may have set thread.gsbase while this
			 * thread was running, with its IPI still on the way
			 */
			if (!boot_cpu_has(X86_FEATURE_FSGSBASE))
				fa_gs_write(gs);
			return true;
		}
		/* inherited over fork(): the block is a private copy */
		if (!copy_from_user(hdr, (void __user *)(gs + FA_ST_SELF), sizeof(hdr)) &&
		    hdr[0] == gs && hdr[1] == FA_MAGIC)
			return true;
		pr_info("%s[%d] uses %%gs itself, fakeavx disabled for it\n",
			current->comm, current->pid);
		fm->enabled = false;
		return false;
	}
	if (current->thread.gsindex)
		return false;
	gs = fa_pool_take(fm, current->pid);
	if (!gs)
		return false;
	fa_gs_write(gs);
	return true;
}

/*
 * A new thread must not share its creator's state block. Runs in atomic
 * context in the creator, before the new task first runs.
 */
static int fa_new_task(struct kprobe *kp, struct pt_regs *regs)
{
	struct task_struct *p = (struct task_struct *)regs->di;
	struct fa_mm *fm;

	if (!p || !p->mm || p->mm != current->mm || p->vfork_done)
		return 0;
	rcu_read_lock();
	fm = fa_mm_find(p->mm);
	/*
	 * Also when the creator has no block (it never trapped): the new
	 * thread may still reach code another thread has patched.
	 */
	if (fm && fm->enabled && (fa_gs_read() || !current->thread.gsindex)) {
		unsigned long blk = fa_pool_take(fm, p->pid);

		if (!blk)
			pr_warn_ratelimited("%s[%d]: no free state block for new thread\n",
					    current->comm, current->pid);
		p->thread.gsbase = blk;
		if (fm->nfree < FA_POOL_LOW && !test_and_set_bit(0, &fm->refill_pending))
			queue_work(fa_wq, &fm->refill_work);
	}
	rcu_read_unlock();
	return 0;
}

/* IPI: a running thread whose thread.gsbase was just set loads it */
static void fa_gs_reload(void *mm)
{
	unsigned long v;

	if (current->mm != mm || (current->flags & PF_KTHREAD) || current->thread.gsindex ||
	    !current->thread.gsbase)
		return;
	fa_rdmsrq(MSR_KERNEL_GS_BASE, v);
	if (!v)
		fa_wrmsrq(MSR_KERNEL_GS_BASE, current->thread.gsbase);
}

static bool fa_needs_block(struct task_struct *t)
{
	return t != current && t->mm == current->mm && !(t->flags & (PF_EXITING | PF_KTHREAD)) &&
	       !READ_ONCE(t->thread.gsbase) && !t->thread.gsindex;
}

/*
 * Give a state block to every thread of the process that has none, when
 * the process gets its fa_mm. A thread created before that never gets one
 * from fa_new_task(), and gets one in fa_slow() only if it traps itself;
 * but it can reach code another thread has patched, and the stubs there use
 * %gs (found by bench/fakeavx-stress.ts; tests/guest/prethread_test).
 *
 * Without FSGSBASE (no CPU fakeavx is for has it) the kernel loads a
 * thread's GS base from thread.gsbase when it switches the thread in and
 * never reads it back, so setting the field is enough for a thread that is
 * not running; one that is gets the MSR written by fa_gs_reload(). With
 * FSGSBASE a context switch saves the live base over the field: nothing is
 * done there, as before.
 */
static void fa_setup_threads(struct fa_mm *fm)
{
	struct task_struct *t;
	int need = 0, given = 0;

	if (!fm->enabled || current->mm != fm->mm || get_nr_threads(current) < 2 ||
	    boot_cpu_has(X86_FEATURE_FSGSBASE))
		return;
	rcu_read_lock();
	for_each_thread(current, t)
		need += fa_needs_block(t);
	rcu_read_unlock();
	if (!need)
		return;
	while (READ_ONCE(fm->nfree) < need + FA_POOL_LOW && !fa_pool_grow(fm))
		;
	rcu_read_lock();
	for_each_thread(current, t) {
		unsigned long blk;

		if (!fa_needs_block(t))
			continue;
		blk = fa_pool_take(fm, t->pid);
		if (!blk)
			break;
		/* from 0 only: the thread may be taking one itself in fa_thread_setup() */
		if (cmpxchg(&t->thread.gsbase, 0UL, blk))
			fa_pool_owns(fm, blk, t->pid, true);	/* back to the pool */
		else
			given++;
	}
	rcu_read_unlock();
	if (given)
		on_each_cpu(fa_gs_reload, fm->mm, 1);
	stat_prethreads += given;
}

static int fa_task_exit(struct kprobe *kp, struct pt_regs *regs)
{
	struct fa_mm *fm;
	unsigned long gs;

	if (!current->mm)
		return 0;
	gs = fa_gs_read();
	if (!gs)
		return 0;
	rcu_read_lock();
	fm = fa_mm_find(current->mm);
	if (fm)
		fa_pool_owns(fm, gs, current->pid, true);
	rcu_read_unlock();
	return 0;
}

static struct kprobe fa_kp_new = {
	.symbol_name = "wake_up_new_task",
	.pre_handler = fa_new_task,
};

static struct kprobe fa_kp_exit = {
	.symbol_name = "do_exit",
	.pre_handler = fa_task_exit,
};

/* ------------------------------------------------------------------ */
/* code cache                                                          */

static bool fa_near(unsigned long a, unsigned long b)
{
	long d = (long)(a - b);

	return d > -FA_NEAR && d < FA_NEAR;
}

/*
 * Room left above the heap for it to grow. Code cache regions can be placed
 * anywhere within reach, so they keep a wide berth. A short-patch window has
 * no choice: its place is dictated by the bytes after the instruction, and
 * the kernel puts the heap up to 1 GB above the program at random, so a
 * 1 GB gap refused most windows above the program in some runs and none in
 * others. If the heap ever grows into a window, brk() fails and malloc
 * carries on with mmap().
 */
#define FA_HEAP_GAP		(1UL << 30)
#define FA_HEAP_GAP_WINDOW	(16UL << 20)

/* Why an instruction that should have been patched was not (it then traps every time). */
enum {
	FW_OK, FW_HEAP, FW_STACK, FW_RANGE, FW_BUSY, FW_LIMIT, FW_NOMEM,
	FW_BORROWED, FW_BYTES, FW_REL, FW_POKE, FW_EVHOT,
};

static const char *const fa_why[] = {
	[FW_OK] = "?",
	[FW_HEAP] = "its stub window is too close above the heap",
	[FW_STACK] = "its stub window is too close to the stack",
	[FW_RANGE] = "its stub window is outside the usable address range",
	[FW_BUSY] = "its stub window is taken by another mapping",
	[FW_LIMIT] = "the process has too many code cache regions",
	[FW_NOMEM] = "out of memory",
	[FW_BORROWED] = "a short patch just before it already uses its first bytes",
	[FW_BYTES] = "the bytes after it do not match the jump (they changed)",
	[FW_REL] = "its stub is out of jump range",
	[FW_POKE] = "the code could not be written",
	[FW_EVHOT] = "the integer instruction after it, rewritten so it could be patched, was jumped to too often",
};

/* Keep clear of where the heap and the stack may still want to grow. */
static int fa_addr_ok(struct mm_struct *mm, unsigned long a, unsigned long size,
		      unsigned long heap_gap)
{
	if (a < (1UL << 20) || a + size > TASK_SIZE_MAX - PAGE_SIZE || a + size < a)
		return FW_RANGE;
	if (a + size > mm->start_brk && a < mm->brk + heap_gap)
		return FW_HEAP;
	if (a + size > mm->start_stack - (1UL << 30) && a < mm->start_stack + (1UL << 20))
		return FW_STACK;
	return FW_OK;
}

/* addr == 0: anywhere. *why (optional) receives the reason for a failure. */
static struct fa_region *fa_region_map_why(struct fa_mm *fm, unsigned long addr,
					   unsigned long size, bool blob, int *why)
{
	unsigned long flags = MAP_PRIVATE | MAP_ANONYMOUS;
	struct fa_region *r;
	u64 t;
	int w;

	if (fm->nregions >= FA_MAX_REGIONS) {
		if (why)
			*why = FW_LIMIT;
		return NULL;
	}
	if (addr) {
		w = fa_addr_ok(fm->mm, addr, size, blob ? FA_HEAP_GAP : FA_HEAP_GAP_WINDOW);
		if (w) {
			if (why)
				*why = w;
			return NULL;
		}
		flags |= MAP_FIXED_NOREPLACE;
	}
	r = kzalloc(sizeof(*r), GFP_KERNEL);
	if (!r) {
		if (why)
			*why = FW_NOMEM;
		return NULL;
	}
	t = ktime_get_ns();
	addr = vm_mmap(NULL, addr, size, PROT_READ | PROT_EXEC, flags, 0);
	stat_ns_map += ktime_get_ns() - t;
	if (IS_ERR_VALUE(addr)) {
		if (why)
			*why = (long)addr == -EEXIST ? FW_BUSY : FW_NOMEM;
		kfree(r);
		return NULL;
	}
	if (blob && access_process_vm(current, addr, (void *)fa_blob, sizeof(fa_blob),
				      FOLL_WRITE | FOLL_FORCE) != sizeof(fa_blob)) {
		vm_munmap(addr, size);
		kfree(r);
		return NULL;
	}
	r->start = addr;
	r->size = size;
	r->has_blob = blob;
	INIT_LIST_HEAD(&r->free);
	if (why)
		*why = FW_OK;
	r->used = blob ? ALIGN(sizeof(fa_blob), 64) : 0;
	list_add(&r->list, &fm->regions);
	fm->nregions++;
	return r;
}

static struct fa_region *fa_region_map(struct fa_mm *fm, unsigned long addr,
				       unsigned long size, bool blob)
{
	return fa_region_map_why(fm, addr, size, blob, NULL);
}

/*
 * First address for size bytes in r that lies in [lo, hi), or 0: space given
 * back first (fa_cache_free()), then above r->used. fa_take() takes it.
 */
static unsigned long fa_alloc_in(struct fa_region *r, unsigned long lo, unsigned long hi,
				 unsigned long size)
{
	struct fa_ext *e;
	unsigned long a;

	size = ALIGN(size, 16);		/* what fa_take() takes */
	list_for_each_entry(e, &r->free, list) {
		a = ALIGN(max(e->start, lo), 16);
		if (a < hi && a + size <= e->end)
			return a;
	}
	a = ALIGN(max(r->start + r->used, lo), 16);
	if (a >= hi || a + size > r->start + r->size)
		return 0;
	return a;
}

/* [s, e) of r is free again: keep the list sorted and merged, and lower used at the top. */
static void fa_ext_add(struct fa_region *r, unsigned long s, unsigned long e)
{
	struct fa_ext *x, *prev = NULL, *n;

	if (s >= e)
		return;
	if (e == r->start + r->used) {
		r->used = s - r->start;
		x = list_empty(&r->free) ? NULL : list_last_entry(&r->free, struct fa_ext, list);
		if (x && x->end == s) {
			r->used = x->start - r->start;
			r->free_bytes -= x->end - x->start;
			list_del(&x->list);
			kfree(x);
		}
		return;
	}
	list_for_each_entry(x, &r->free, list) {
		if (x->start > s)
			break;
		prev = x;
	}
	r->free_bytes += e - s;
	if (prev && prev->end == s) {
		prev->end = e;
		n = list_next_entry(prev, list);
		if (!list_entry_is_head(n, &r->free, list) && n->start == e) {
			prev->end = n->end;
			list_del(&n->list);
			kfree(n);
		}
		return;
	}
	if (!list_entry_is_head(x, &r->free, list) && x->start == e) {
		x->start = s;
		return;
	}
	n = kmalloc(sizeof(*n), GFP_KERNEL);
	if (!n) {
		r->free_bytes -= e - s;	/* lost until the process exits, as before */
		return;
	}
	n->start = s;
	n->end = e;
	list_add_tail(&n->list, &x->list);	/* before x, or at the end */
}

/* Take [a, a + len) that fa_alloc_in() returned. */
static void fa_take(struct fa_region *r, unsigned long a, unsigned long len)
{
	unsigned long end = a + ALIGN(len, 16), top = r->start + r->used;
	struct fa_ext *e, *n;

	list_for_each_entry(e, &r->free, list) {
		if (a < e->start || end > e->end)
			continue;
		r->free_bytes -= end - a;
		if (a == e->start && end == e->end) {
			list_del(&e->list);
			kfree(e);
		} else if (a == e->start) {
			e->start = end;
		} else if (end == e->end) {
			e->end = a;
		} else {
			n = kmalloc(sizeof(*n), GFP_KERNEL);
			if (n) {
				n->start = end;
				n->end = e->end;
				list_add(&n->list, &e->list);
			} else {
				r->free_bytes -= e->end - end;	/* lost */
			}
			e->end = a;
		}
		return;
	}
	if (end <= top)
		return;		/* not ours to take: cannot happen */
	if (a > top)
		fa_ext_add(r, top, a);	/* the gap below it, never written */
	r->used = end - r->start;
}

/* Give [a, a + len) of r back, filled with int3: a stale jump there faults. */
static void fa_cache_free(struct fa_region *r, unsigned long a, unsigned long len)
{
	static const u8 int3[1024] = { [0 ... 1023] = 0xcc };
	unsigned long p;

	len = ALIGN(len, 16);
	for (p = a; p < a + len; p += sizeof(int3))
		access_process_vm(current, p, (void *)int3,
				  min_t(unsigned long, sizeof(int3), a + len - p),
				  FOLL_WRITE | FOLL_FORCE);
	fa_ext_add(r, a, a + len);
	stat_reclaimed += len;
}

/* Records keyed inside freed code cache space (fa_retarget() makes them). */
static void fa_tr_erase_in(struct fa_mm *fm, unsigned long a, unsigned long len)
{
	struct fa_tr *tr;
	unsigned long idx;

	xa_for_each_range(&fm->tr, idx, tr, a, a + len - 1) {
		tr = xa_erase(&fm->tr, idx);
		if (tr)
			fa_tr_put(fm, tr, FA_RECLAIM);
	}
}

static void fa_body_put(struct fa_mm *fm, struct fa_body *b, int mode)
{
	if (!b || --b->refs != 0)
		return;		/* != 0: not again while it is being freed (refs < 0) */
	if (mode == FA_RECLAIM) {
		b->refs = -1;
		fa_tr_erase_in(fm, b->start, b->len);
		fa_cache_free(b->r, b->start, b->len);
		kfree(b);
	} else if (mode == FA_TEARDOWN || b->single) {
		kfree(b);	/* JIT code: a thread may still be in it; its space stays taken */
	} else if (fa_chain_push(&fm->orphans, b->gip, b, next)) {
		kfree(b);	/* its space stays taken */
	}
}

static void fa_tr_put(struct fa_mm *fm, struct fa_tr *tr, int mode)
{
	if (mode == FA_RECLAIM && tr->own_len) {
		fa_tr_erase_in(fm, tr->own, tr->own_len);
		fa_cache_free(tr->own_r, tr->own, tr->own_len);
	}
	fa_body_put(fm, tr->body, mode);
	if (mode == FA_TEARDOWN)
		kfree(tr);
	else
		kfree_rcu(tr, rcu);
}

/*
 * A record replaced, or dropped, while its code is still mapped: a guest
 * jump may still lead to its stub, so it is kept (fm->retired) until the
 * code is unmapped. JIT code is never patched: its records go at once and
 * their space stays taken, as it always did.
 */
static void fa_tr_retire(struct fa_mm *fm, unsigned long ip, struct fa_tr *tr)
{
	bool keep = tr->body ? !tr->body->single : tr->own_len;

	if (!keep) {
		fa_tr_put(fm, tr, FA_KEEP);
		return;
	}
	if (fa_chain_push(&fm->retired, ip, tr, rnext))
		fa_tr_put(fm, tr, FA_KEEP);
}

/*
 * Free what fa_mn_invalidate() took out of the tables, and give its code
 * cache space back. Called at a trap, with fm->lock held, in the process.
 */
static void fa_reclaim(struct fa_mm *fm)
{
	struct llist_node *n;

	for (n = llist_del_all(&fm->dead_body); n;) {
		struct fa_body *b = llist_entry(n, struct fa_body, dead), *nx;

		n = n->next;
		for (; b; b = nx) {
			nx = b->next;
			b->refs = 1;
			fa_body_put(fm, b, FA_RECLAIM);
		}
	}
	for (n = llist_del_all(&fm->dead_ex); n;) {
		struct fa_exit *e = llist_entry(n, struct fa_exit, dead);

		n = n->next;
		fa_exits_free(fm, e, FA_RECLAIM);
	}
	for (n = llist_del_all(&fm->dead_tr); n;) {
		struct fa_tr *t = llist_entry(n, struct fa_tr, dead);

		n = n->next;
		fa_trs_free(fm, t, FA_RECLAIM);
	}
}

/* A region that starts with the helper blob, within rel32 reach of ip if possible. */
static struct fa_region *fa_region_get(struct fa_mm *fm, unsigned long ip)
{
	const unsigned long step = 32UL << 20;
	unsigned long base = ip & ~(step - 1);
	struct fa_region *r, *any = NULL;
	int i, j;

	list_for_each_entry(r, &fm->regions, list) {
		if (!r->has_blob ||
		    r->size - r->used + r->free_bytes < FA_BODY_MAX + FA_ENTRY_MAX * FA_RG_ITEMS ||
		    !fa_alloc_in(r, 0, ULONG_MAX, FA_BODY_MAX))
			continue;
		if (fa_near(r->start, ip) && fa_near(r->start + r->size, ip))
			return r;
		any = r;
	}
	for (i = 1; i < 58; i++) {
		for (j = 0; j < 2; j++) {
			if (j == 0 && i * step + (1UL << 20) > base)
				continue;
			r = fa_region_map(fm, j ? base + i * step : base - i * step,
					  FA_REGION_SIZE, true);
			if (r)
				return r;
		}
	}
	/* nothing free nearby: anywhere will do, but such sites are never patched */
	return any ? any : fa_region_map(fm, 0, FA_REGION_SIZE, true);
}

/*
 * A stub address in [lo, hi), used for instructions shorter than a 5-byte
 * jump: the displacement bytes that would spill into the following
 * instruction are chosen to be the bytes that are already there, which
 * confines the stub to a 16 MB (4-byte instruction) or 64 KB (3-byte
 * instruction) window.
 */
static struct fa_region *fa_window_get(struct fa_mm *fm, unsigned long lo,
				       unsigned long hi, unsigned long size,
				       unsigned long *addr, int *why)
{
	struct fa_region *r;
	int k, w = FW_RANGE;

	list_for_each_entry(r, &fm->regions, list) {
		*addr = fa_alloc_in(r, lo, hi, size);
		if (*addr)
			return r;
	}
	if (hi - lo > (1UL << 20)) {
		for (k = 0; k < 15; k++) {
			r = fa_region_map_why(fm, PAGE_ALIGN(lo) + ((unsigned long)k << 20),
					      256UL << 10, false, &w);
			if (r)
				goto got;
			if (w == FW_HEAP || w == FW_STACK || w == FW_RANGE || w == FW_LIMIT)
				break;	/* the rest of the window is no better */
		}
		*why = w;
		return NULL;
	}
	r = fa_region_map_why(fm, PAGE_ALIGN(lo), 64UL << 10, false, &w);
	if (!r)
		r = fa_region_map_why(fm, PAGE_ALIGN(lo), 8UL << 10, false, &w);
	if (!r) {
		*why = w;
		return NULL;
	}
got:
	*addr = fa_alloc_in(r, lo, hi, size);
	if (!*addr)
		*why = FW_BUSY;
	return *addr ? r : NULL;
}

static int fa_poke(unsigned long addr, const void *buf, int len)
{
	u64 t = ktime_get_ns();
	int ret = access_process_vm(current, addr, (void *)buf, len,
				    FOLL_WRITE | FOLL_FORCE) == len ? 0 : -EFAULT;

	stat_ns_poke += ktime_get_ns() - t;
	stat_pokes++;
	return ret;
}

static void fa_nop(void *unused)
{
}

/*
 * Serialize every CPU between the steps of a patch (see fa_patch_site()).
 * Not needed while the process has a single thread: patches go to its
 * private copies of the pages and to its own code cache, no other CPU runs
 * its code, and its own CPU returns to it with iret, which serializes.
 * (mm_users counts every thread and every temporary user of the mm.)
 */
static void fa_sync(void)
{
	u64 t;

	if (current->mm && atomic_read(&current->mm->mm_users) == 1) {
		stat_syncs_skipped++;
		return;
	}
	t = ktime_get_ns();

	on_each_cpu(fa_nop, NULL, 1);
	stat_ns_sync += ktime_get_ns() - t;
	stat_syncs++;
}

/* Only read-only file-backed text is patched: JITs may copy or checksum their code. */
static bool fa_patchable(struct fa_mm *fm, unsigned long ip, int len)
{
	struct vm_area_struct *vma;
	bool ok;

	mmap_read_lock(fm->mm);
	vma = vma_lookup(fm->mm, ip);
	ok = vma && vma->vm_file && !(vma->vm_flags & (VM_WRITE | VM_SHARED)) &&
	     ip + len <= vma->vm_end;
	mmap_read_unlock(fm->mm);
	return ok;
}

/* Is addr in one of our code cache regions (anonymous, executable, not writable)? */
static bool fa_in_cache(struct fa_mm *fm, unsigned long addr)
{
	struct vm_area_struct *vma;
	bool ret;

	mmap_read_lock(fm->mm);
	vma = vma_lookup(fm->mm, addr);
	ret = vma && !vma->vm_file && (vma->vm_flags & (VM_EXEC | VM_WRITE)) == VM_EXEC;
	mmap_read_unlock(fm->mm);
	return ret;
}

/*
 * The target of a short patch j (3 or 4) bytes before ip that would borrow
 * ip's first bytes, or 0 if there is none. b: the 8 bytes from ip - 4.
 */
static unsigned long fa_short_target(struct fa_mm *fm, unsigned long ip, const u8 *b, int j)
{
	unsigned long t;
	s32 rel;

	if (b[4 - j] != 0xe9)
		return 0;
	memcpy(&rel, b + 5 - j, 4);
	t = ip - j + 5 + (long)rel;
	return fa_in_cache(fm, t) ? t : 0;
}

/*
 * Does a short patch just before ip borrow the first bytes of the instruction
 * at ip as part of its jump displacement? Such a patch is a jump located 3
 * or 4 bytes back that lands in one of our code cache regions (anonymous,
 * executable, not writable). This is derived from memory rather than
 * remembered, so it also holds for patches inherited over fork().
 */
static bool fa_borrowed(struct fa_mm *fm, unsigned long ip)
{
	u8 b[8];

	if (copy_from_user(b, (void __user *)(ip - 4), 8))
		return true;
	return fa_short_target(fm, ip, b, 3) || fa_short_target(fm, ip, b, 4);
}

/*
 * Replace the guest instruction with "jmp stub".
 *
 * Other threads may be executing this code. The same scheme as the kernel's
 * text_poke_bp() is used: first make the instruction's leading byte one that
 * traps (a VEX prefix always raises #UD on this CPU, so VEX instructions are
 * already in that state), then write the displacement, then the jump opcode,
 * with a serializing IPI on every CPU between the steps. A thread that traps
 * in between is sent to the stub by the #UD handler. tr->bytes always
 * describes what memory currently holds.
 *
 * For instructions shorter than 5 bytes only the instruction's own bytes are
 * written; the caller placed the stub so that the rest of the displacement
 * equals the bytes that follow (see fa_window_get()). Nothing that overlaps
 * those borrowed bytes may be patched afterwards, or that jump would silently
 * change its target: see fa_borrowed().
 */
static int fa_write_jmp(struct fa_tr *tr, unsigned long ip, const u8 *jmp, int plen)
{
	u8 b;

	if (tr->bytes[0] != 0xc4 && tr->bytes[0] != 0xc5) {
		b = 0xc4;
		if (fa_poke(ip, &b, 1))
			return FW_POKE;
		tr->bytes[0] = b;
		fa_sync();
	}
	if (fa_poke(ip + 1, jmp + 1, plen - 1))
		return FW_POKE;
	memcpy(tr->bytes + 1, jmp + 1, plen - 1);
	fa_sync();
	if (fa_poke(ip, jmp, 1))
		return FW_POKE;
	tr->bytes[0] = jmp[0];
	fa_sync();
	return FW_OK;
}

static int fa_patch_site(struct fa_mm *fm, struct fa_tr *tr, unsigned long ip,
			 const u8 *bytes)
{
	long rel = (long)(tr->stub - (ip + 5));
	s32 rel32 = (s32)rel;
	int plen = min_t(int, tr->len, 5), ret;
	u8 jmp[5];

	if (rel != rel32)
		return FW_REL;
	jmp[0] = 0xe9;
	memcpy(jmp + 1, &rel32, 4);
	if (memcmp(jmp + plen, bytes + plen, 5 - plen))
		return FW_BYTES;
	if (fa_borrowed(fm, ip))
		return FW_BORROWED;
	ret = fa_write_jmp(tr, ip, jmp, plen);
	if (ret)
		return ret;
	stat_patched++;
	if (tr->len < 5)
		stat_patched_short++;
	return FW_OK;
}

/*
 * Eviction. A 3- or 4-byte instruction's jump takes its top displacement
 * byte(s) from the instruction after it. When those bytes put the stub
 * window where nothing can be mapped - a VEX prefix (0xc4/0xc5), or any byte
 * of 0x80 or more, means 1-2 GB below the instruction, which in a non-PIE
 * program (text at a few MB) is below address 0 - and that next instruction
 * is itself one of ours in the same region, its first byte(s) are rewritten
 * instead: byte 0 becomes an opcode that is invalid in 64-bit mode, chosen
 * so that the window lies somewhere usable (for a 3-byte instruction, byte 1
 * is free as well).
 *
 * The region runs the next instruction from its translation, so the
 * rewritten bytes only execute when something jumps straight to it. That
 * raises #UD, and its record (bytes updated like a patch's) sends it to its
 * entry, just as for an inner instruction that was not patched. Its own
 * patch, if it had one, is lost; stat_evict_traps counts such entries.
 *
 * After fork() the child has the memory but not the records. So the stub
 * carries a struct fa_ev_rec at FA_EV_OFF, which fa_evicted_find() reaches
 * through the jump that borrows the rewritten bytes.
 */
#define FA_EV_MAGIC	0x76456146	/* "FaEv" */
#define FA_EV_OFF	ALIGN(FA_ENTRY_MAX, 16)

struct fa_ev_rec {
	u32 magic;
	u8 len;			/* the rewritten instruction's length */
	u8 nf;			/* how many of its bytes were rewritten (1, 2) */
	u8 kind;		/* FA_EV_OURS, FA_EV_INT */
	u8 slen;		/* the short instruction's length (5 - nf) */
	u64 ip;			/* the rewritten instruction's address */
	u64 entry;		/* where it is translated */
	u64 sip;		/* the short instruction's address */
	u8 s_orig[4];		/* the short instruction's bytes, before its jump */
	u8 n_orig[2];		/* the rewritten bytes, before */
	u8 pad[2];
};

/* An evicted integer instruction entered directly this often gets its bytes back. */
#define FA_EVICT_HITS	16

#define FA_EV_SIZE	(FA_EV_OFF + sizeof(struct fa_ev_rec))

/* 64-bit mode #UD opcodes that are not prefixes (0x62 left out: EVEX) */
static const u8 fa_ud_op[] = {
	0x06, 0x07, 0x0e, 0x16, 0x17, 0x1e, 0x1f, 0x27, 0x2f, 0x37, 0x3f, 0x60, 0x61,
};

/* Can h be the displacement's top byte (len 4) or top two bytes (len 3)? */
static bool fa_ev_ok(unsigned int h, int len)
{
	int i;

	if (len == 3 && h >= 0x8000)
		return false;	/* byte 1, the top byte, must stay positive */
	for (i = 0; i < ARRAY_SIZE(fa_ud_op); i++)
		if ((h & 0xff) == fa_ud_op[i])
			return len == 3 || h < 0x100;
	return false;
}

/*
 * A stub address for the short instruction at ip (length len) with the
 * displacement's top bits h chosen by fa_ev_ok(); nb receives the bytes for
 * the next instruction. Existing regions are tried first.
 */
static struct fa_region *fa_ev_window(struct fa_mm *fm, unsigned long ip, int len,
				      unsigned long *addr, u8 *nb)
{
	const int shift = 8 * (len - 1);
	const unsigned long base = ip + 5, hmax = len == 4 ? 0xff : 0xffff;
	unsigned long h, want;
	struct fa_region *r;
	int tries = 0, why;

	list_for_each_entry(r, &fm->regions, list) {
		unsigned long a0 = max(ALIGN(r->start + r->used, 16), base), a1 = r->start + r->size;

		if (a0 + FA_EV_SIZE > a1)
			continue;
		for (h = (a0 - base) >> shift; h <= hmax && h <= (a1 - FA_EV_SIZE - base) >> shift;
		     h++) {
			if (!fa_ev_ok(h, len))
				continue;
			*addr = fa_alloc_in(r, base + (h << shift), base + ((h + 1) << shift),
					    FA_EV_SIZE);
			if (*addr)
				goto got;
		}
	}
	/* a new mapping: start above the heap, where the windows can be */
	want = max(fm->mm->brk, ip) + FA_HEAP_GAP_WINDOW;
	for (h = want > base ? (want - base) >> shift : 0; h <= hmax && tries < 32; h++) {
		if (!fa_ev_ok(h, len))
			continue;
		tries++;
		r = fa_window_get(fm, base + (h << shift), base + ((h + 1) << shift), FA_EV_SIZE,
				  addr, &why);
		if (r)
			goto got;
	}
	return NULL;
got:
	nb[0] = h & 0xff;
	nb[1] = h >> 8;		/* used for len 3 only */
	return r;
}

/* Write the next instruction's new first byte(s); byte 0 first, so it traps from then on. */
static int fa_ev_poke(struct fa_tr *ntr, unsigned long nip, const u8 *nb, int nf)
{
	int k;

	for (k = 0; k < nf; k++) {
		if (fa_poke(nip + k, nb + k, 1))
			return FW_POKE;
		ntr->bytes[k] = nb[k];
		fa_sync();
	}
	return FW_OK;
}

static struct fa_tr *fa_tr_store(struct fa_mm *fm, unsigned long ip, u64 stub,
				 const u8 *bytes, int len);

/*
 * Is an eviction worth undoing when the evicted instruction is entered
 * directly too often? An integer instruction never trapped before. One of
 * ours had its own jump if its first byte was e9, which eviction took and
 * an undo gives back. One of ours without a jump trapped on direct entry
 * anyway: undoing would only make the short instruction trap as well.
 */
static bool fa_ev_undoable(int kind, u8 first)
{
	return kind == FA_EV_INT || (kind == FA_EV_OURS && first == 0xe9);
}

/* Find the record of an instruction rewritten by eviction, in a process that lacks it (fork). */
static struct fa_tr *fa_evicted_find(struct fa_mm *fm, unsigned long ip, const u8 *buf, int n)
{
	struct fa_ev_rec rec;
	struct fa_tr *tr;
	u8 b[8];
	int j;

	if (copy_from_user(b, (void __user *)(ip - 4), 8))
		return NULL;
	for (j = 4; j >= 3; j--) {
		unsigned long stub = fa_short_target(fm, ip, b, j);

		if (!stub || copy_from_user(&rec, (void __user *)(stub + FA_EV_OFF), sizeof(rec)))
			continue;
		if (rec.magic != FA_EV_MAGIC || rec.ip != ip || rec.sip != ip - j || rec.slen != j ||
		    rec.nf != 5 - j || rec.len < rec.nf || rec.len > n || rec.len > 15 ||
		    (rec.kind != FA_EV_OURS && rec.kind != FA_EV_INT) || !fa_in_cache(fm, rec.entry))
			continue;
		tr = fa_tr_store(fm, ip, rec.entry, buf, rec.len);
		if (tr) {
			tr->evicted = rec.kind;
			tr->ev_undo = fa_ev_undoable(rec.kind, rec.n_orig[0]);
			tr->ev_rec = stub + FA_EV_OFF;
		}
		return tr;
	}
	return NULL;
}

static u32 fa_report_unpatched(struct fa_mm *fm, unsigned long ip, const u8 *bytes, int len,
				int why, unsigned long lo, unsigned long hi);

/*
 * An evicted instruction (tr, at ip) is entered directly too often: give it
 * its bytes back, and the short instruction before it, whose jump borrowed
 * them, goes back to trapping. Only where that helps (fa_ev_undoable()): an
 * integer instruction runs as it is again, one of ours gets its own jump
 * back. The short instruction traps by nature (it is one of ours), so the
 * order is: its byte 0 -> 0xc4 (a VEX prefix, traps whatever follows), its
 * other bytes back, the evicted instruction's bytes back (last first, so a
 * jump is complete before its e9 returns), then the short instruction's
 * byte 0; a serializing IPI after each. Called with fm->lock held.
 */
static void fa_ev_undo(struct fa_mm *fm, unsigned long ip, struct fa_tr *tr)
{
	struct fa_ev_rec rec;
	struct fa_tr *str;
	u8 b[5], c4 = 0xc4;
	int k;

	if (copy_from_user(&rec, (void __user *)tr->ev_rec, sizeof(rec)) ||
	    rec.magic != FA_EV_MAGIC || rec.ip != ip || rec.kind != tr->evicted ||
	    !fa_ev_undoable(rec.kind, rec.n_orig[0]) ||
	    rec.slen < 3 || rec.slen > 4 || rec.nf != 5 - rec.slen || rec.sip + rec.slen != ip)
		return;
	if (copy_from_user(b, (void __user *)rec.sip, 5) || b[0] != 0xe9 ||
	    memcmp(b + rec.slen, tr->bytes, rec.nf))
		return;		/* not the state eviction left */
	/*
	 * The short instruction's record follows memory at every step, so a
	 * thread trapping there in between (or after a failed write) is sent
	 * to its stub rather than having c4 ... decoded as something else. A
	 * forked child may lack it: its stub is the one this record follows.
	 */
	str = xa_load(&fm->tr, rec.sip);
	if (!str || str->len != rec.slen || memcmp(str->bytes, b, rec.slen))
		str = fa_tr_store(fm, rec.sip, tr->ev_rec - FA_EV_OFF, b, rec.slen);
	if (!str)
		return;

	if (fa_poke(rec.sip, &c4, 1))
		return;
	str->bytes[0] = c4;
	fa_sync();
	if (fa_poke(rec.sip + 1, rec.s_orig + 1, rec.slen - 1))
		return;
	memcpy(str->bytes + 1, rec.s_orig + 1, rec.slen - 1);
	fa_sync();
	for (k = rec.nf - 1; k >= 0; k--) {
		if (fa_poke(ip + k, rec.n_orig + k, 1))
			return;
		tr->bytes[k] = rec.n_orig[k];
		fa_sync();
	}
	tr->evicted = 0;
	if (fa_poke(rec.sip, rec.s_orig, 1))
		return;
	str->bytes[0] = rec.s_orig[0];
	fa_sync();
	if (!str->unp)
		str->unp = fa_report_unpatched(fm, rec.sip, rec.s_orig, rec.slen, FW_EVHOT, 0, 0);
	stat_evict_undone++;
}

/*
 * An instruction meant to be patched was not: it will trap on every
 * execution. Say which one and why, in dmesg (rate limited) and in
 * /proc/fakeavx/unpatched (the last FA_UNP of them).
 */
#define FA_UNP	64

/* fa_divert() outcomes, after core/divert.c's own */
enum {
	FA_DV_FILE = FA_DV_AMBIG + 1, FA_DV_TAKEN, FA_DV_CHANGED, FA_DV_REGION, FA_DV_PATCH,
	FA_DV_N
};

static const char *const fa_dv_why[FA_DV_N] = {
	[FA_DV_OK] = "diverted",
	[FA_DV_NOSYNC] = "no function start found before it",
	[FA_DV_DESYNC] = "decoding from the function start does not reach it",
	[FA_DV_NOLONG] = "no instruction of 5 bytes or more leads straight to it",
	[FA_DV_AMBIG] = "function starts disagree on the instructions before it",
	[FA_DV_FILE] = "its file could not be read",
	[FA_DV_TAKEN] = "the instruction before it is translated already",
	[FA_DV_CHANGED] = "the code in memory differs from the file",
	[FA_DV_REGION] = "the code before it cannot be translated",
	[FA_DV_PATCH] = "the instruction before it could not be patched",
};

struct fa_unp {
	char comm[TASK_COMM_LEN];
	pid_t pid;
	char path[128];
	unsigned long off, ip, lo, hi, heap_lo, heap_hi;
	u8 bytes[15], len, why;
	u8 dv;			/* fa_divert() outcome + 1, 0: not tried */
	long dv_back;		/* bytes before ip it diverted at */
	u32 seq;
	atomic_long_t hits;
};

static struct fa_unp fa_unp[FA_UNP];
static u32 fa_unp_seq;
static DEFINE_SPINLOCK(fa_unp_lock);

/* Count a trap at an instruction reported unpatched. Lock-free, approximate. */
static void fa_unp_hit(u32 seq)
{
	struct fa_unp *u = &fa_unp[seq % FA_UNP];

	if (READ_ONCE(u->seq) == seq)
		atomic_long_inc(&u->hits);
}

static void fa_unp_divert(u32 seq, int dv, long back)
{
	struct fa_unp *u = &fa_unp[seq % FA_UNP];

	spin_lock(&fa_unp_lock);
	if (u->seq == seq) {
		u->dv = dv + 1;
		u->dv_back = back;
	}
	spin_unlock(&fa_unp_lock);
}

/* Returns the entry's sequence number, for fa_unp_hit(). */
static u32 fa_report_unpatched(struct fa_mm *fm, unsigned long ip, const u8 *bytes, int len,
				int why, unsigned long lo, unsigned long hi)
{
	struct vm_area_struct *vma;
	struct fa_unp u = { 0 };
	char *buf = kmalloc(PATH_MAX, GFP_KERNEL), *p = NULL;

	stat_unpatched++;
	get_task_comm(u.comm, current);
	u.pid = task_tgid_nr(current);
	u.ip = ip;
	u.len = min(len, 15);
	memcpy(u.bytes, bytes, u.len);
	u.why = why;
	u.lo = lo;
	u.hi = hi;
	mmap_read_lock(fm->mm);
	u.heap_lo = fm->mm->start_brk;
	u.heap_hi = fm->mm->brk;
	vma = vma_lookup(fm->mm, ip);
	if (vma && vma->vm_file) {
		u.off = ip - vma->vm_start + (vma->vm_pgoff << PAGE_SHIFT);
		if (buf)
			p = file_path(vma->vm_file, buf, PATH_MAX);
	} else {
		u.off = ip;
	}
	mmap_read_unlock(fm->mm);
	strscpy(u.path, !IS_ERR_OR_NULL(p) ? p : "?", sizeof(u.path));
	kfree(buf);

	spin_lock(&fa_unp_lock);
	if (!++fa_unp_seq)
		fa_unp_seq = 1;
	u.seq = fa_unp_seq;
	fa_unp[u.seq % FA_UNP] = u;
	spin_unlock(&fa_unp_lock);

	if (lo)
		pr_info_ratelimited("%s[%d] %s+%#lx: %d-byte instruction %*ph not patched, traps every time: %s (window %#lx-%#lx, heap %#lx-%#lx)\n",
				    u.comm, u.pid, u.path, u.off, u.len, u.len, u.bytes,
				    fa_why[why], lo, hi, u.heap_lo, u.heap_hi);
	else
		pr_info_ratelimited("%s[%d] %s+%#lx: %d-byte instruction %*ph not patched, traps every time: %s\n",
				    u.comm, u.pid, u.path, u.off, u.len, u.len, u.bytes,
				    fa_why[why]);
	return u.seq;
}

static int fa_unp_show(struct seq_file *m, void *v)
{
	unsigned int i, n;

	seq_puts(m, "# program[pid] file+offset bytes: traps since; reason [stub window] [heap]; diverted?\n");
	spin_lock(&fa_unp_lock);
	n = min(fa_unp_seq, (u32)FA_UNP);
	for (i = 0; i < n; i++) {
		const struct fa_unp *u = &fa_unp[(fa_unp_seq - n + 1 + i) % FA_UNP];

		seq_printf(m, "%s[%d] %s+%#lx %*ph: %ld traps; %s", u->comm, u->pid, u->path,
			   u->off, u->len, u->bytes, atomic_long_read(&u->hits), fa_why[u->why]);
		if (u->lo)
			seq_printf(m, " [window %#lx-%#lx] [heap %#lx-%#lx, window starts %+ld MB from heap end]",
				   u->lo, u->hi, u->heap_lo, u->heap_hi,
				   ((long)u->lo - (long)u->heap_hi) / (1L << 20));
		if (u->dv == FA_DV_OK + 1)
			seq_printf(m, "; diverted %ld bytes before it, at +%#lx", u->dv_back,
				   u->off - u->dv_back);
		else if (u->dv)
			seq_printf(m, "; not diverted: %s", fa_dv_why[u->dv - 1]);
		seq_putc(m, '\n');
	}
	spin_unlock(&fa_unp_lock);
	return 0;
}

static int fa_unp_open(struct inode *inode, struct file *file)
{
	return single_open(file, fa_unp_show, NULL);
}

static const struct proc_ops fa_unp_proc_ops = {
	.proc_open = fa_unp_open,
	.proc_read = seq_read,
	.proc_lseek = seq_lseek,
	.proc_release = single_release,
};

/* ------------------------------------------------------------------ */
/* #UD handling                                                        */

static int fa_read_insn(unsigned long ip, u8 *buf)
{
	int n = 15;

	if (!copy_from_user(buf, (void __user *)ip, n))
		return n;
	n = PAGE_SIZE - (ip & ~PAGE_MASK);
	if (n >= 15 || copy_from_user(buf, (void __user *)ip, n))
		return 0;
	return n;
}

static struct fa_tr *fa_tr_store(struct fa_mm *fm, unsigned long ip, u64 stub,
				 const u8 *bytes, int len)
{
	struct fa_tr *tr = kzalloc(sizeof(*tr), GFP_KERNEL), *old;

	if (!tr)
		return NULL;
	tr->stub = stub;
	tr->len = len;
	memcpy(tr->bytes, bytes, len);
	old = xa_store(&fm->tr, ip, tr, GFP_KERNEL);
	if (xa_is_err(old)) {
		kfree(tr);
		return NULL;
	}
	if (old)
		fa_tr_retire(fm, ip, old);
	return tr;
}

static int fa_rd(void *ctx, u64 addr, u8 *buf, int n)
{
	return fa_read_insn(addr, buf);
}

static struct fa_tr *fa_make_entry(struct fa_mm *fm, struct fa_region *main,
				   const struct fa_rgn *rg, const struct fa_ritem *it,
				   bool may_patch);

/*
 * May the instruction after it (short, its jump window unusable) be evicted
 * (see fa_ev_window())? It must follow it in the same block of the region,
 * its first bytes must be what the region read and borrowed by nothing, and
 * its own jump (if it is short) must not be what leads a forked child to
 * another eviction record.
 *
 * An instruction of ours already has its record and entry. An integer one
 * the region carries gets them here (it never trapped, so it has none: one
 * that has, e.g. from fa_divert(), is left alone); *kind tells which.
 * cur: the 5 bytes from it->ip.
 */
static struct fa_tr *fa_ev_next(struct fa_mm *fm, struct fa_region *main,
				const struct fa_rgn *rg, const struct fa_ritem *it,
				const u8 *cur, int *kind)
{
	const struct fa_ritem *nx = it + 1;
	int nf = 5 - it->len;
	struct fa_tr *ntr, *nt2;

	if (nx >= rg->it + rg->n || it->has_link || nx->ip != it->ip + it->len ||
	    (nx->kind != FA_R_OURS && nx->kind != FA_R_PLAIN) || nx->len < nf)
		return NULL;
	ntr = xa_load(&fm->tr, nx->ip);
	if (nx->kind == FA_R_OURS) {
		/* patched already, likely (highest address first): its record follows memory */
		if (!ntr || !ntr->stub || ntr->evicted || ntr->len < nf ||
		    memcmp(ntr->bytes, cur + it->len, nf))
			return NULL;
	} else if (ntr || memcmp(nx->bytes, cur + it->len, nf)) {
		return NULL;	/* integer: never touched, so still what the region read */
	}
	if (fa_borrowed(fm, nx->ip) || !fa_patchable(fm, nx->ip, nx->len))
		return NULL;
	nt2 = xa_load(&fm->tr, nx->ip + nx->len);
	if (nt2 && nt2->evicted)
		return NULL;
	if (nx->kind == FA_R_PLAIN) {
		ntr = fa_make_entry(fm, main, rg, nx, false);
		if (!ntr || !ntr->stub)
			return NULL;
	}
	*kind = nx->kind == FA_R_OURS ? FA_EV_OURS : FA_EV_INT;
	return ntr;
}

/*
 * Give one guest instruction of a freshly built region its way in: an entry
 * stub (borrow registers, jump to the instruction's place in the body), a
 * translation record, and if possible a jump patched over the instruction.
 */
static struct fa_tr *fa_make_entry(struct fa_mm *fm, struct fa_region *main,
				   const struct fa_rgn *rg, const struct fa_ritem *it,
				   bool may_patch)
{
	const struct fa_regmap *map = rg->has_map ? &rg->map : NULL;
	unsigned long ip = it->ip, target = rg->out_addr + it->off, addr = 0;
	bool want_patch = may_patch && patch && it->nread >= 5 && it->len >= 3 &&
			  fa_patchable(fm, ip, it->len);
	struct fa_region *r = NULL;
	u8 stub[FA_ENTRY_MAX], cur[5], nb[2], old[2];
	struct fa_tr *tr, *ntr = NULL;	/* ntr: the next instruction, if evicted */
	int n, why = FW_OK, nf = 5 - it->len, ev_kind = 0;
	u32 unp = 0, own_len = 0;

	/* what follows may have been patched since the region was read */
	if (want_patch && copy_from_user(cur, (void __user *)ip, 5))
		want_patch = false;

	if (want_patch && it->len < 5) {
		/* displacement bytes fixed by what follows the instruction */
		int shift = 8 * (it->len - 1);
		u32 fixed = 0;
		unsigned long lo;

		memcpy(&fixed, cur + it->len, 5 - it->len);
		lo = ip + 5 + (long)(s32)(fixed << shift);
		r = fa_window_get(fm, lo, lo + (1UL << shift), FA_ENTRY_MAX, &addr, &why);
		if (!r && evict && it->kind == FA_R_OURS) {
			ntr = fa_ev_next(fm, main, rg, it, cur, &ev_kind);
			if (ntr)
				r = fa_ev_window(fm, ip, it->len, &addr, nb);
			if (!r && ntr && ev_kind == FA_EV_INT) {
				/* made for nothing: an integer instruction needs no record */
				if (xa_erase(&fm->tr, ip + it->len) == ntr)	/* not unmapped meanwhile */
					fa_tr_retire(fm, ip + it->len, ntr);
			}
			if (!r)
				ntr = NULL;
		}
		if (!r && it->kind == FA_R_OURS) {
			stat_short_refused++;	/* will trap on every execution */
			unp = fa_report_unpatched(fm, ip, it->bytes, it->len, why, lo,
						  lo + (1UL << shift));
		}
		if (!r)
			want_patch = false;
	}
	if (!r && !map) {
		addr = target;		/* nothing to set up: enter the body directly */
	} else {
		if (!r) {
			r = main;
			addr = fa_alloc_in(r, 0, ULONG_MAX, FA_ENTRY_MAX);
			if (!addr)
				return NULL;
		}
		n = fa_emit_entry(stub, addr, map, target);
		if (fa_poke(addr, stub, n))
			return NULL;
		own_len = ntr ? ALIGN(FA_EV_SIZE, 16) : ALIGN(n, 16);
		fa_take(r, addr, own_len);
		if (ntr) {
			struct fa_ev_rec rec = {
				.magic = FA_EV_MAGIC, .len = ntr->len, .nf = nf, .kind = ev_kind,
				.slen = it->len, .ip = ip + it->len, .entry = ntr->stub, .sip = ip,
			};

			memcpy(rec.s_orig, it->bytes, it->len);
			memcpy(rec.n_orig, ntr->bytes, nf);
			if (fa_poke(addr + FA_EV_OFF, &rec, sizeof(rec)))
				return NULL;
		}
	}
	tr = fa_tr_store(fm, ip, addr, it->bytes, it->len);
	if (!tr)
		return NULL;
	if (own_len) {
		tr->own_r = r;
		tr->own = addr;
		tr->own_len = own_len;
	}
	if (fm->cur_body) {
		tr->body = fm->cur_body;
		fm->cur_body->refs++;
	}
	if (want_patch && ntr) {
		memcpy(old, ntr->bytes, nf);
		why = fa_ev_poke(ntr, ip + it->len, nb, nf);
		memcpy(cur + it->len, ntr->bytes, nf);
		if (!why)
			why = fa_patch_site(fm, tr, ip, cur);
		if (why) {
			/* put the next instruction back: last byte first, byte 0 keeps it trapping */
			while (--nf >= 0)
				if (ntr->bytes[nf] != old[nf] && !fa_poke(ip + it->len + nf, &old[nf], 1)) {
					ntr->bytes[nf] = old[nf];
					fa_sync();
				}
			unp = fa_report_unpatched(fm, ip, it->bytes, it->len, why, 0, 0);
		} else {
			atomic_long_set(&ntr->hits, 0);
			ntr->ev_rec = addr + FA_EV_OFF;
			ntr->ev_undo = fa_ev_undoable(ev_kind, old[0]);
			ntr->evicted = ev_kind;
			stat_evicted++;
			if (ev_kind == FA_EV_INT)
				stat_evicted_int++;
		}
		want_patch = false;
	}
	if (want_patch) {
		why = fa_patch_site(fm, tr, ip, cur);
		/* an integer instruction that is not patched just keeps running as it is */
		if (why && it->kind == FA_R_OURS)
			unp = fa_report_unpatched(fm, ip, it->bytes, it->len, why, 0, 0);
	}
	tr->unp = unp;
	return tr;
}

static bool fa_is_ours(unsigned long ip)
{
	struct fa_insn in;
	u8 buf[16];
	int n = fa_read_insn(ip, buf);

	return n && !fa_decode(buf, n, ip, &in) && in.kind != FA_K_XGETBV;
}

/* Is ip one of the sites fa_warm_up() is translating? */
static bool fa_warm_known(struct fa_mm *fm, unsigned long ip)
{
	u64 o = ip - fm->warm_base;
	int lo = 0, hi = fm->warm_n;

	while (lo < hi) {
		int mid = lo + (hi - lo) / 2;

		if (fm->warm_offs[mid] == o)
			return true;
		if (fm->warm_offs[mid] < o)
			lo = mid + 1;
		else
			hi = mid;
	}
	return false;
}

/* Does the first block of the region run straight from its entry into ip? */
static bool fa_rgn_reaches(const struct fa_rgn *rg, unsigned long ip)
{
	int k;

	for (k = 0; k < rg->n; k++) {
		const struct fa_ritem *it = &rg->it[k];

		if (it->ip == ip)
			return it->kind == FA_R_OURS;
		if (it->has_link || k + 1 == rg->n || it->ip + it->len != rg->it[k + 1].ip)
			return false;
	}
	return false;
}

/*
 * Region exits. A region leaves for code it does not contain with a jump to
 * the guest address. When that is an AVX instruction that could not be
 * patched, or integer code that falls into one a few instructions on, and
 * fa_divert() cannot help because the exit does not go through the
 * instruction it patches (say a "vzeroupper; ret" tail that a loop's
 * conditional jumps lead to, beyond what the region took in), the exit
 * traps every time it is taken. So such exits are remembered, under the AVX
 * instruction, and once it has trapped FA_DIVERT_HITS times without a patch
 * they are made to jump to a translation of their target instead
 * (fa_retarget()): its stub, or for integer code a region built from there
 * (as fa_divert() builds one, but not patched in). The jump is rewritten in
 * the code cache the way a guest site is patched (fa_write_jmp()), with a
 * record for the exit address, so a thread that meets the jump half-written
 * is sent to the same place. An exit built later is aimed there from the
 * start where that translation exists (fa_exits_aim()), and remembered
 * otherwise, for the next trap.
 *
 * The translation is then entered without the check of the instruction's
 * bytes that a trap makes, as a region runs its copy of the code it took in
 * unchecked. So, as for a region, only read-only file-backed text: the
 * target must be in the same mapping as the region's start.
 */
static bool fa_rel32(u8 *jmp, unsigned long at, unsigned long target)
{
	long rel = (long)(target - (at + 5));
	s32 rel32 = (s32)rel;

	if (rel != rel32)
		return false;
	jmp[0] = 0xe9;
	memcpy(jmp + 1, &rel32, 4);
	return true;
}

/* ip's translation, if it has one and memory is still as its record says */
static struct fa_tr *fa_tr_current(struct fa_mm *fm, unsigned long ip)
{
	struct fa_tr *tr = xa_load(&fm->tr, ip);
	u8 b[15];

	if (!tr || !tr->stub ||
	    copy_from_user(b, (void __user *)ip, tr->len) || memcmp(b, tr->bytes, tr->len))
		return NULL;
	return tr;
}

/* The AVX instruction at ip, or that ip falls into over a few integer ones; 0 if none. */
#define FA_RT_INT	4

static unsigned long fa_avx_at(unsigned long ip, unsigned long hi)
{
	struct fa_insn in;
	struct fa_int ii;
	u8 buf[16];
	u16 xmm;
	int k, n;

	for (k = 0; k <= FA_RT_INT && ip < hi; k++) {
		n = fa_read_insn(ip, buf);
		if (!n)
			return 0;
		if (!fa_decode(buf, n, ip, &in))
			return in.kind != FA_K_XGETBV ? ip : 0;
		if ((fa_decode_int(buf, n, ip, &ii) && fa_decode_sse(buf, n, ip, &ii, &xmm)) ||
		    ii.kind != FA_I_PLAIN)
			return 0;
		ip += ii.len;
	}
	return 0;
}

/*
 * A region was built at addr, not yet written to the cache. Find its exits
 * that lead to an AVX instruction (fm->rt_avx[]), and aim those where it is
 * known to keep trapping at their target's translation, if there is one.
 */
static void fa_exits_aim(struct fa_mm *fm, const struct fa_rgn *rg, unsigned long addr)
{
	struct vm_area_struct *vma;
	unsigned long lo = 0, hi = 0;
	u32 j;

	for (j = 0; j < rg->nexit; j++)
		fm->rt_avx[j] = 0;
	if (!retarget || !patch)
		return;
	mmap_read_lock(fm->mm);
	vma = vma_lookup(fm->mm, rg->entry_ip);
	if (vma && vma->vm_file && !(vma->vm_flags & (VM_WRITE | VM_SHARED))) {
		lo = vma->vm_start;
		hi = vma->vm_end;
	}
	mmap_read_unlock(fm->mm);

	for (j = 0; j < rg->nexit; j++) {
		unsigned long t = rg->exits[j].ip, at = addr + rg->exits[j].jmp, a;
		u8 *p = fm->buf + rg->exits[j].jmp;
		struct fa_tr *tr, *atr;
		s32 rel;

		if (t < lo || t >= hi || p[0] != 0xe9)
			continue;	/* other text, or out of rel32 reach (ff 25) */
		memcpy(&rel, p + 1, 4);
		if (at + 5 + (long)rel != t)
			continue;
		tr = xa_load(&fm->tr, t);
		if (tr && tr->bytes[0] == 0xe9)
			continue;	/* patched: does not trap */
		a = fa_avx_at(t, hi);
		atr = a ? xa_load(&fm->tr, a) : NULL;
		if (!a || (atr && atr->stub && atr->bytes[0] == 0xe9))
			continue;
		tr = atr && atr->rt_done ? fa_tr_current(fm, t) : NULL;
		if (tr && fa_rel32(p, at, tr->stub))
			stat_retargeted++;
		else
			fm->rt_avx[j] = a;
	}
}

/* ... and once it is there, remember the others (see fa_retarget()). */
static void fa_exits_note(struct fa_mm *fm, const struct fa_rgn *rg, unsigned long addr)
{
	u32 j;

	for (j = 0; j < rg->nexit; j++) {
		unsigned long a = fm->rt_avx[j];
		struct fa_exit *e;

		if (!a)
			continue;
		e = kmalloc(sizeof(*e), GFP_KERNEL);
		if (!e)
			return;
		e->at = addr + rg->exits[j].jmp;
		e->t = rg->exits[j].ip;
		e->body = fm->cur_body;
		if (fa_chain_push(&fm->exits, a, e, next)) {
			kfree(e);
			return;
		}
		if (e->body)
			e->body->refs++;
	}
}

static struct fa_tr *fa_translate_region(struct fa_mm *fm, unsigned long ip,
					 const u8 *buf, int nread, unsigned long via);

/*
 * The instruction at ip (record tr, checked against memory) keeps trapping:
 * make the region exits that lead to it jump to a translation of their
 * target. Called with fm->lock held.
 */
static void fa_retarget(struct fa_mm *fm, unsigned long ip, struct fa_tr *tr)
{
	struct fa_exit *e = xa_erase(&fm->exits, ip), *nx;

	tr->rt_done = 1;
	for (; e; e = nx) {
		struct fa_tr *xt, *ttr = tr;
		u8 cur[5], jmp[5];
		s32 rel;

		nx = e->next;
		if (copy_from_user(cur, (void __user *)e->at, 5) || cur[0] != 0xe9)
			goto next;
		memcpy(&rel, cur + 1, 4);
		if (e->at + 5 + (long)rel != e->t)
			goto next;	/* aimed elsewhere already */
		if (e->t != ip) {
			/* integer code before it: its translation, or a region from there */
			ttr = fa_tr_current(fm, e->t);
			if (!ttr)
				ttr = fa_translate_region(fm, ip, NULL, 0, e->t);
			if (!ttr || !ttr->stub)
				goto next;
		}
		if (!fa_rel32(jmp, e->at, ttr->stub))
			goto next;
		xt = fa_tr_store(fm, e->at, ttr->stub, cur, 5);
		if (xt && !fa_write_jmp(xt, e->at, jmp, 5))
			stat_retargeted++;
next:
		fa_body_put(fm, e->body, FA_KEEP);
		kfree(e);
	}
}

/*
 * Translate the code around ip as a region (see core/region.c) and hook its
 * instructions up. Returns the translation record for ip.
 *
 * With via, the region starts there instead, at an instruction that falls
 * through to ip, which is translated already (see fa_divert()). Returns the
 * record for via, or NULL if the region does not run into ip.
 *
 * Code that is not read-only and file-backed (JIT output, writable memory)
 * gets one instruction per translation, never a region. A translation is
 * only checked against the bytes of the instruction it starts at (its record),
 * and a JIT rewrites code in place: a region would keep running its copy of
 * the instructions after that one when they change (tests/guest/jit_test).
 *
 * The region's other AVX instructions run in it whenever it is entered at
 * ip, so their entries (stub, record, patch) are only for being entered
 * directly, from outside the region; most never are. With lazy they get
 * none: one that is entered that way traps then, and gets a region of its
 * own, its address recorded in the warm-up list. Entries are made where they
 * are known to be needed: ip, the warm-up list's other sites (while it is
 * translated), and what a short instruction with an entry needs after it -
 * the next instruction's final bytes for its jump's displacement, or its
 * record to evict it (see fa_make_entry()).
 */
static struct fa_tr *fa_translate_region(struct fa_mm *fm, unsigned long ip,
					 const u8 *buf, int nread, unsigned long via)
{
	static const struct { u8 max_items, no_map; } tries[] = {
		{ 0, 0 }, { 0, 1 }, { 1, 1 },
	};
	struct fa_region *main = fa_region_get(fm, ip);
	struct fa_rgn *rg = fm->rg;
	u8 order[FA_RG_ITEMS];
	bool need[FA_RG_ITEMS];		/* gets an entry now */
	unsigned long addr, fresh = via ? 0 : ip;	/* gets an entry even if known */
	bool single = !fa_patchable(fm, ip, 1);
	struct fa_body *body, *saved;
	int i, j, cand, ret = -1;

	if (!main)
		return NULL;
	addr = fa_alloc_in(main, 0, ULONG_MAX, FA_BODY_MAX);
	if (!addr)
		return NULL;
	for (i = 0; i < ARRAY_SIZE(tries) && ret < 0; i++) {
		rg->read = fa_rd;
		rg->ctx = NULL;
		rg->entry_ip = via ?: ip;
		rg->out = fm->buf;
		rg->cap = FA_BODY_MAX;
		rg->out_addr = addr;
		rg->blob_addr = main->start;
		rg->exit_thunk = 0;
		rg->max_items = single ? 1 : tries[i].max_items;
		rg->no_map = tries[i].no_map;
		rg->no_sse41 = no_sse41;
		u64 t = ktime_get_ns();

		ret = fa_region_build(rg);
		stat_ns_build += ktime_get_ns() - t;
	}
	if (via && (ret < 0 || !fa_rgn_reaches(rg, ip)))
		return NULL;
	if (!via && (ret < 0 || rg->it[0].kind != FA_R_OURS))
		return fa_tr_store(fm, ip, 0, buf, min(nread, 15));
	if (!single)
		fa_exits_aim(fm, rg, addr);
	if (fa_poke(addr, fm->buf, rg->len))
		return NULL;
	fa_take(main, addr, rg->len);
	body = kzalloc(sizeof(*body), GFP_KERNEL);	/* if not, its space stays taken */
	if (body) {
		body->r = main;
		body->start = addr;
		body->len = ALIGN(rg->len, 16);
		body->gip = via ?: ip;
		body->single = single;
	}
	saved = fm->cur_body;
	fm->cur_body = body;	/* fa_make_entry() and fa_exits_note() take references */
	if (!single)
		fa_exits_note(fm, rg, addr);
	stat_translated += rg->n;
	stat_regions++;
	if (rg->has_map)
		stat_regions_borrowing++;

	/* successors follow in it[] (fa_ev_next()), so one pass carries a chain */
	for (i = 0; i < rg->n; i++) {
		const struct fa_ritem *it = &rg->it[i];

		need[i] = it->kind == FA_R_OURS &&
			  (!lazy || it->ip == fresh || (fm->warm_n && fa_warm_known(fm, it->ip)));
		if (i && need[i - 1] && rg->it[i - 1].len < 5 && !rg->it[i - 1].has_link &&
		    rg->it[i - 1].ip + rg->it[i - 1].len == it->ip && it->kind == FA_R_OURS)
			need[i] = true;
	}

	/*
	 * Highest address first: an instruction too short for a 5-byte jump
	 * borrows displacement bytes from the one after it, which therefore
	 * has to reach its final form first.
	 */
	for (i = 0; i < rg->n; i++) {
		for (j = i; j > 0 && rg->it[order[j - 1]].ip < rg->it[i].ip; j--)
			order[j] = order[j - 1];
		order[j] = i;
	}
	for (i = 0; i < rg->n; i++) {
		const struct fa_ritem *it = &rg->it[order[i]];
		bool may_patch = true;

		if (it->kind != FA_R_OURS || (it->ip != fresh && xa_load(&fm->tr, it->ip)))
			continue;
		if (!need[order[i]]) {
			stat_lazy++;
			continue;
		}
		if (it->len < 5 && !xa_load(&fm->tr, it->ip + it->len) &&
		    fa_is_ours(it->ip + it->len)) {
			/* its successor is not settled yet: leave it for a later trap */
			if (it->ip != fresh)
				continue;
			may_patch = false;
		}
		fa_make_entry(fm, main, rg, it, may_patch);
	}

	/*
	 * An AVX instruction that could not be patched would trap every time
	 * its block is entered from untranslated code. Divert the block
	 * earlier instead, at an integer instruction long enough for a jump.
	 */
	cand = -1;
	for (i = 0; patch && i < rg->n; i++) {
		const struct fa_ritem *it = &rg->it[i];
		struct fa_tr *tr;

		if (i && rg->it[i - 1].has_link)
			cand = -1;	/* new block */
		if (it->kind != FA_R_OURS) {
			if (cand == -1 && it->kind != FA_R_JMP && it->len >= 5 &&
			    !xa_load(&fm->tr, it->ip))
				cand = i;
			continue;
		}
		tr = xa_load(&fm->tr, it->ip);
		if (!tr && !need[i])
			continue;	/* lazy: it traps when entered directly, if ever */
		if (cand >= 0 && (!tr || (tr->stub && tr->bytes[0] != 0xe9))) {
			tr = fa_make_entry(fm, main, rg, &rg->it[cand], true);
			if (tr && tr->bytes[0] == 0xe9)
				stat_patched_int++;
			cand = -2;
		}
	}
	/* entered at via, as fa_retarget() needs, even where it cannot be patched */
	if (via && !xa_load(&fm->tr, via))
		fa_make_entry(fm, main, rg, &rg->it[0], false);
	fm->cur_body = saved;
	if (body && !body->refs) {
		body->refs = 1;		/* nothing enters it: an orphan from the start */
		fa_body_put(fm, body, FA_KEEP);
	}
	return xa_load(&fm->tr, via ?: ip);
}

/*
 * The instruction at ip (translated, record tr) could not be patched and
 * keeps trapping. Patch the instruction before it instead, if that one is
 * long enough and certainly an instruction (see core/divert.c), with a jump
 * to a region that runs both. Called with fm->lock held.
 */
#define FA_DV_SPAN	(64 << 10)

static int fa_divert(struct fa_mm *fm, unsigned long ip, struct fa_tr *tr)
{
	struct vm_area_struct *vma;
	struct file *file = NULL;
	unsigned long base = 0, end = 0;
	loff_t pos = 0;
	u64 x;
	u8 *buf, mem[FA_DV_BACK];
	int n = 0, ret;
	struct fa_tr *xt;

	mmap_read_lock(fm->mm);
	vma = vma_lookup(fm->mm, ip);
	if (vma && vma->vm_file && !(vma->vm_flags & (VM_WRITE | VM_SHARED))) {
		file = get_file(vma->vm_file);
		base = max(vma->vm_start, ip > FA_DV_SPAN ? ip - FA_DV_SPAN : 0);
		end = min(vma->vm_end, ip + 32);
		pos = (vma->vm_pgoff << PAGE_SHIFT) + (base - vma->vm_start);
	}
	mmap_read_unlock(fm->mm);
	if (!file)
		return FA_DV_FILE;
	buf = kvmalloc(end - base, GFP_KERNEL);
	if (buf)
		n = kernel_read(file, buf, end - base, &pos);
	fput(file);
	if (n <= 0 || ip + tr->len > base + n) {
		kvfree(buf);
		return FA_DV_FILE;
	}

	ret = fa_find_divert(buf, base, n, ip, &x);
	if (ret)
		goto out;
	ret = FA_DV_TAKEN;
	if (xa_load(&fm->tr, x))
		goto out;
	/* what will run must be what was decoded */
	ret = FA_DV_CHANGED;
	if (ip - x > sizeof(mem) || copy_from_user(mem, (void __user *)x, ip - x) ||
	    memcmp(mem, buf + (x - base), ip - x) ||
	    memcmp(tr->bytes, buf + (ip - base), tr->len))
		goto out;
	ret = FA_DV_REGION;
	xt = fa_translate_region(fm, ip, NULL, 0, x);
	if (!xt)
		goto out;
	ret = FA_DV_PATCH;
	if (xt->bytes[0] != 0xe9)
		goto out;
	ret = FA_DV_OK;
	stat_diverted++;
out:
	kvfree(buf);
	if (tr->unp)
		fa_unp_divert(tr->unp, ret, ret ? 0 : ip - x);
	return ret;
}

static bool fa_warm_up(struct fa_mm *fm, unsigned long ip);
static void fa_warm_note(unsigned long ip);

/*
 * Sleepable part of the #UD handler. Returns with regs->ip either pointing
 * at a translation or unchanged; in the latter case the instruction is
 * re-executed and the next trap takes whatever decision was recorded here.
 */
static void fa_slow(struct pt_regs *regs)
{
	unsigned long ip = regs->ip;
	struct fa_mm *fm;
	struct fa_insn in;
	struct fa_tr *tr;
	u8 buf[16];
	u64 t0 = ktime_get_ns();
	bool noted = false;
	int n;

	stat_slow++;
	fm = fa_mm_get(current->mm);
	if (!fm) {
		force_sig(SIGILL);
		return;
	}
	if (!fm->enabled)
		return;

	/* which binary is this, and does CPUID need answering for it? */
	n = fa_read_insn(ip, buf);
	if (n && !fa_decode(buf, n, ip, &in) && in.kind != FA_K_XGETBV)
		/*
		 * AVX code in a process told AVX is there (FAKEAVX=avx2) says
		 * nothing about the file: that is what it was told to choose.
		 * Marking the file would make CPUID report AVX to every later
		 * run, and its JIT (Bun, Claude Code) then writes AVX code
		 * that traps on every execution.
		 */
		fa_note_file(ip, in.kind == FA_K_VEX && fm->cpuid_mode != 2);

	mutex_lock(&fm->lock);
	fa_reclaim(fm);
	n = fa_read_insn(ip, buf);
	if (!n)
		goto out;	/* unreadable */
	if (buf[0] == 0xe9)
		goto setup;	/* patched in the meantime: the jump runs, the stub needs %gs */

	tr = xa_load(&fm->tr, ip);
	if (!tr || n < tr->len || memcmp(buf, tr->bytes, tr->len)) {
		if (fa_decode(buf, n, ip, &in) < 0) {
			/* rewritten by eviction in the parent of this process? */
			tr = fa_evicted_find(fm, ip, buf, n);
			if (tr)
				goto found;
			/* an encoding the decoder does not know: say so, the program dies */
			stat_unsupported++;
			pr_info_ratelimited("%s[%d]: unsupported instruction at %lx: %*ph\n",
					    current->comm, current->pid, ip, min(n, 15), buf);
			if (!fa_tr_store(fm, ip, 0, buf, min(n, 15)))
				force_sig(SIGILL);
			goto out;
		}
		if (in.kind == FA_K_XGETBV) {
			/* XCR0: x87, SSE and AVX state enabled */
			if (regs->cx == 0) {
				regs->ax = 7;
				regs->dx = 0;
				regs->ip += in.len;
			} else if (!fa_tr_store(fm, ip, 0, buf, in.len)) {
				force_sig(SIGILL);
			}
			goto out;
		}
		/*
		 * This file's known sites first, ip among them, most likely. They
		 * may have changed ip: patched (just run the jump), or rewritten as
		 * an evicted neighbor (its record says so). Anything else must
		 * still match a record exactly, or be translated now.
		 */
		if (fa_warm_up(fm, ip)) {
			n = fa_read_insn(ip, buf);
			if (!n)
				goto out;
			if (buf[0] == 0xe9)
				goto setup;
			tr = xa_load(&fm->tr, ip);
			if (tr && tr->stub && n >= tr->len && !memcmp(buf, tr->bytes, tr->len))
				goto found;
			if (fa_decode(buf, n, ip, &in) < 0 || in.kind == FA_K_XGETBV)
				goto out;	/* changed under us: decide on the next trap */
		}
		tr = fa_translate_region(fm, ip, buf, n, 0);
		if (!tr) {
			force_sig(SIGILL);
			goto out;
		}
		if (tr->stub)
			noted = true;
		if (!tr->stub) {
			stat_unsupported++;
			pr_info_ratelimited("%s[%d]: unsupported instruction at %lx: %*ph\n",
					    current->comm, current->pid, ip, in.len, buf);
		}
	}
found:
	if (!tr->stub)
		goto out;
	if (tr->evicted && tr->ev_undo && atomic_long_read(&tr->hits) >= FA_EVICT_HITS) {
		tr->ev_undo = 0;	/* once: on failure it stays evicted */
		fa_ev_undo(fm, ip, tr);
		if (!tr->evicted)
			goto out;	/* its own bytes again: it runs as it is, or jumps */
	}
	if (tr->unp && !tr->dv_tried && atomic_long_read(&tr->hits) >= FA_DIVERT_HITS &&
	    divert && patch) {
		tr->dv_tried = 1;
		fa_divert(fm, ip, tr);
	}
	if (tr->unp && atomic_long_read(&tr->hits) >= FA_DIVERT_HITS && retarget && patch)
		fa_retarget(fm, ip, tr);
	if (!fa_thread_setup(fm)) {
		if (fm->enabled)
			force_sig(SIGILL);
		goto out;
	}
	regs->ip = tr->stub;
	goto out;
setup:
	/* ip now jumps into the code cache, whose stubs use this thread's state block */
	if (!fa_thread_setup(fm) && fm->enabled)
		force_sig(SIGILL);
out:
	mutex_unlock(&fm->lock);
	if (noted)
		fa_warm_note(ip);
	stat_ns_slow += ktime_get_ns() - t0;
}

static int fa_die(struct notifier_block *nb, unsigned long val, void *data)
{
	struct die_args *args = data;
	struct pt_regs *regs = args->regs;
	struct fa_mm *fm;
	struct fa_tr *tr;
	u8 buf[16];

	if (val != DIE_TRAP || args->trapnr != X86_TRAP_UD)
		return NOTIFY_DONE;
	if (!user_mode(regs) || !user_64bit_mode(regs) ||
	    !(regs->flags & X86_EFLAGS_IF) || !current->mm ||
	    (current->flags & PF_KTHREAD))
		return NOTIFY_DONE;

	/* Fast path: already translated. We are inside the chain's RCU section. */
	fm = fa_mm_find(current->mm);
	if (fm) {
		if (!fm->enabled)
			return NOTIFY_DONE;
		tr = xa_load(&fm->tr, regs->ip);
		if (tr && !copy_from_user_nofault(buf, (void __user *)regs->ip, tr->len) &&
		    !memcmp(buf, tr->bytes, tr->len)) {
			if (!tr->stub)
				return NOTIFY_DONE;	/* genuinely unsupported: SIGILL */
			if (fa_gs_read()) {
				if (tr->unp) {
					/* reported unpatched: count, and try fa_divert() at some point */
					fa_unp_hit(tr->unp);
					if (atomic_long_inc_return(&tr->hits) >= FA_DIVERT_HITS && patch &&
					    ((!READ_ONCE(tr->dv_tried) && READ_ONCE(divert)) ||
					     (READ_ONCE(retarget) && xa_load(&fm->exits, regs->ip))))
						goto slow;
				}
				if (tr->evicted) {
					stat_evict_traps++;
					if (READ_ONCE(tr->ev_undo) &&
					    atomic_long_inc_return(&tr->hits) >= FA_EVICT_HITS)
						goto slow;	/* fa_ev_undo() */
				}
				regs->ip = tr->stub;
				stat_fast++;
				return NOTIFY_STOP;
			}
		}
	}

	/*
	 * Slow path: must sleep (user memory, mmap). The notifier chain is
	 * walked under rcu_read_lock(); step out of it for the duration. This
	 * is only sound because we then return NOTIFY_STOP, which makes
	 * notifier_call_chain() stop without looking at the chain again, and
	 * because fa_inflight keeps the module around (see fa_exit()).
	 */
slow:
	atomic_inc(&fa_inflight);
	rcu_read_unlock();
	local_irq_enable();
	fa_slow(regs);
	local_irq_disable();
	rcu_read_lock();
	atomic_dec(&fa_inflight);
	return NOTIFY_STOP;
}

static struct notifier_block fa_nb = {
	.notifier_call = fa_die,
	.priority = INT_MAX,
};

/* ------------------------------------------------------------------ */
/* CPUID                                                               */

/*
 * CPUID cannot be made to trap on this hardware, so a uprobe is placed on
 * every cpuid instruction of the binaries that matter, and its handler
 * answers in the CPU's place.
 *
 * Which binaries: any file in which a handled process hit an unsupported
 * instruction. The first time that happens the file's executable segments
 * are walked instruction by instruction (fa_scan_file) to find its cpuid
 * instructions. Userspace can also supply sites (tools/fakeavx-cpuid), and
 * /proc/fakeavx/sites lists everything known so that it can be saved and
 * given back after a reboot.
 *
 * What is added to the real answer: SSE4.1, SSE4.2 and POPCNT always.
 * AVX/AVX2/OSXSAVE only if the binary has been seen executing a VEX-encoded
 * instruction (it uses AVX whatever CPUID says), or the process asked with
 * FAKEAVX=avx2: a program that can do without AVX is faster on its own SSE
 * code paths than on translated AVX.
 */
/* What a file looked like when its warm-up sites were recorded (see fa_warm_note()). */
struct fa_fid {
	u64 ino, size;
	s64 sec;
	u32 nsec;
};

struct fa_file {
	struct list_head list;
	struct inode *inode;
	char *path;
	bool scanned;
	bool avx;		/* seen executing VEX-encoded instructions */
	int nsites;
	struct xarray warm;	/* file offset -> instruction translated on a first trap */
	int nwarm;
	struct fa_fid warm_fid;
};

#define FA_MAX_WARM	16384	/* warm-up sites per file */

struct fa_site {
	struct list_head list;
	struct uprobe_consumer uc;
	struct uprobe *up;
	struct fa_file *ff;
	loff_t off;
};

#define FA_MAX_SITES	4096	/* per file */

static LIST_HEAD(fa_files);
static LIST_HEAD(fa_sites);
static DEFINE_MUTEX(fa_sites_lock);
static struct proc_dir_entry *fa_proc_dir;
static unsigned long stat_cpuid, stat_scans;
module_param(stat_cpuid, ulong, 0444);
module_param(stat_scans, ulong, 0444);

static int fa_cpuid_handler(struct uprobe_consumer *uc, struct pt_regs *regs FA_UPROBE_DATA_ARG)
{
	struct fa_site *st = container_of(uc, struct fa_site, uc);
	u32 leaf = regs->ax, sub = regs->cx, a, b, c, d, max;
	struct fa_mm *fm;
	bool avx;

	if (!current->mm || !user_64bit_mode(regs))
		return 0;
	fm = fa_mm_get(current->mm);
	if (!fm || !fm->enabled)
		return 0;	/* the real instruction runs */
	avx = fm->cpuid_mode == 2 || (fm->cpuid_mode == 0 && READ_ONCE(st->ff->avx));

	cpuid_count(leaf, sub, &a, &b, &c, &d);
	max = cpuid_eax(0);
	switch (leaf) {
	case 0:
		if (avx && a < 7)
			a = 7;
		break;
	case 1:
		c |= BIT(19) | BIT(20) | BIT(23);		/* SSE4.1, SSE4.2, POPCNT */
		if (avx)
			c |= BIT(26) | BIT(27) | BIT(28);	/* XSAVE, OSXSAVE, AVX */
		break;
	case 7:
		if (avx && sub == 0) {
			if (max < 7)
				a = b = c = d = 0;
			b |= BIT(5);				/* AVX2 */
		}
		break;
	}
	regs->ax = a;
	regs->bx = b;
	regs->cx = c;
	regs->dx = d;
	regs->ip += 2;		/* a changed ip makes uprobes skip the instruction */
	stat_cpuid++;
	return 0;
}

/* fa_sites_lock held. path may be NULL if the file is already known. */
static struct fa_file *fa_file_get(struct inode *inode, const char *path)
{
	struct fa_file *ff;

	list_for_each_entry(ff, &fa_files, list)
		if (ff->inode == inode)
			return ff;
	if (!path || !S_ISREG(inode->i_mode))
		return NULL;
	ff = kzalloc(sizeof(*ff), GFP_KERNEL);
	if (!ff)
		return NULL;
	xa_init(&ff->warm);
	ff->path = kstrdup(path, GFP_KERNEL);
	ff->inode = igrab(inode);
	if (!ff->path || !ff->inode) {
		if (ff->inode)
			iput(ff->inode);
		kfree(ff->path);
		kfree(ff);
		return NULL;
	}
	list_add_tail(&ff->list, &fa_files);
	return ff;
}


/* ------------------------------------------------------------------ */
/* Warm-up: a persistent list of translation sites                    */

/*
 * Every instruction a first trap translates is remembered per file (its
 * offset). tools/fakeavx-cpuid saves the list with the cpuid sites and gives
 * it back after a reboot. The first time a process traps in a file with such
 * a list, all of it is translated and patched at once (fa_warm_up()), so the
 * process does not trap for each of them, and usually does it while it has
 * a single thread, when patching needs no IPIs (fa_sync()).
 *
 * Only offsets are stored, never code: a bad list can cost time but cannot
 * put anything into a process. Each offset must still be a translatable
 * instruction, and a list only applies to the file exactly as it was
 * recorded (inode, change time, size; the change time cannot be set back,
 * so any rewrite of the file invalidates it): an offset that is not an
 * instruction start would otherwise be patched in mid-instruction.
 */
static struct fa_fid fa_fid_of(struct inode *inode)
{
	struct timespec64 ct = fa_inode_ctime(inode);

	return (struct fa_fid){ inode->i_ino, i_size_read(inode), ct.tv_sec, ct.tv_nsec };
}

static bool fa_fid_eq(const struct fa_fid *a, const struct fa_fid *b)
{
	return a->ino == b->ino && a->size == b->size && a->sec == b->sec && a->nsec == b->nsec;
}

/* fa_sites_lock held */
static void fa_warm_add(struct fa_file *ff, const struct fa_fid *fid, u64 off)
{
	if (ff->nwarm && !fa_fid_eq(&ff->warm_fid, fid)) {
		stat_warm_stale += ff->nwarm;	/* the file changed: forget the old list */
		xa_destroy(&ff->warm);
		ff->nwarm = 0;
	}
	ff->warm_fid = *fid;
	if (ff->nwarm >= FA_MAX_WARM || off > ULONG_MAX || xa_load(&ff->warm, off))
		return;
	if (!xa_err(xa_store(&ff->warm, off, xa_mk_value(1), GFP_KERNEL)))
		ff->nwarm++;
}

/* The executable, read-only file mapping at ip: its file (referenced) and load base. */
static struct file *fa_warm_file(unsigned long ip, unsigned long *base)
{
	struct vm_area_struct *vma;
	struct file *file = NULL;

	mmap_read_lock(current->mm);
	vma = vma_lookup(current->mm, ip);
	if (vma && vma->vm_file && (vma->vm_flags & VM_EXEC) &&
	    !(vma->vm_flags & (VM_WRITE | VM_SHARED))) {
		file = get_file(vma->vm_file);
		*base = vma->vm_start - (vma->vm_pgoff << PAGE_SHIFT);
	}
	mmap_read_unlock(current->mm);
	return file;
}

/* A first trap at ip was translated: remember it. Called without fm->lock. */
static void fa_warm_note(unsigned long ip)
{
	struct fa_file *ff;
	struct fa_fid fid;
	unsigned long base;
	struct file *file = fa_warm_file(ip, &base);

	if (!file)
		return;
	fid = fa_fid_of(file_inode(file));
	mutex_lock(&fa_sites_lock);
	ff = fa_file_get(file_inode(file), NULL);	/* fa_note_file() made it */
	if (ff)
		fa_warm_add(ff, &fid, ip - base);
	mutex_unlock(&fa_sites_lock);
	fput(file);
}

/*
 * The process traps in this file for the first time: translate every site
 * on its list. Called with fm->lock held, before ip itself is translated.
 */
/* Returns true if it translated anything. */
static bool fa_warm_up(struct fa_mm *fm, unsigned long ip)
{
	struct fa_file *ff;
	struct fa_fid fid;
	unsigned long base, idx;
	struct file *file;
	struct inode *inode;
	void *entry;
	u64 *offs = NULL, t;
	int n = 0, k, done = 0;

	if (!warm || !patch)
		return false;
	file = fa_warm_file(ip, &base);
	if (!file)
		return false;
	inode = file_inode(file);
	fid = fa_fid_of(inode);
	mutex_lock(&fa_sites_lock);
	ff = fa_file_get(inode, NULL);
	if (ff && ff->nwarm && !xa_load(&fm->warmed, (unsigned long)ff) &&
	    !xa_err(xa_store(&fm->warmed, (unsigned long)ff, xa_mk_value(1), GFP_KERNEL))) {
		if (!fa_fid_eq(&ff->warm_fid, &fid)) {
			stat_warm_stale += ff->nwarm;
			xa_destroy(&ff->warm);
			ff->nwarm = 0;
		} else {
			offs = kvmalloc_array(ff->nwarm, sizeof(*offs), GFP_KERNEL);
			if (offs)
				xa_for_each(&ff->warm, idx, entry)
					if (n < ff->nwarm)
						offs[n++] = idx;
		}
	}
	mutex_unlock(&fa_sites_lock);

	t = ktime_get_ns();
	fm->warm_offs = offs;	/* ascending: xa_for_each() */
	fm->warm_n = n;
	fm->warm_base = base;
	for (k = 0; k < n; k++) {
		unsigned long a = base + offs[k];
		struct vm_area_struct *vma;
		struct fa_insn in;
		struct fa_tr *tr;
		u8 buf[16];
		bool ok;
		int len;

		/* still this file, at this offset, and not translated yet */
		mmap_read_lock(current->mm);
		vma = vma_lookup(current->mm, a);
		ok = vma && vma->vm_file && file_inode(vma->vm_file) == inode &&
		     (vma->vm_flags & VM_EXEC) && !(vma->vm_flags & (VM_WRITE | VM_SHARED)) &&
		     a - vma->vm_start + (vma->vm_pgoff << PAGE_SHIFT) == offs[k];
		mmap_read_unlock(current->mm);
		if (!ok || xa_load(&fm->tr, a))
			continue;
		len = fa_read_insn(a, buf);
		if (!len || fa_decode(buf, len, a, &in) || in.kind == FA_K_XGETBV)
			continue;
		tr = fa_translate_region(fm, a, buf, len, 0);
		if (tr && tr->stub) {
			stat_warmed++;
			done++;
		}
		if (fatal_signal_pending(current))
			break;
		cond_resched();
	}
	fm->warm_n = 0;
	fm->warm_offs = NULL;
	stat_ns_warm += ktime_get_ns() - t;
	kvfree(offs);
	fput(file);
	return done > 0;
}

/* fa_sites_lock held */
/* uprobe (un)registration, in both API generations (compat.h) */
static int fa_site_register(struct fa_site *st)
{
#ifdef FA_UPROBE_HANDLE
	st->up = uprobe_register(st->ff->inode, st->off, 0, &st->uc);
	return IS_ERR(st->up) ? PTR_ERR(st->up) : 0;
#else
	return uprobe_register(st->ff->inode, st->off, &st->uc);
#endif
}

/* every site in fa_sites; returns once no handler can run any more */
static void fa_sites_unregister(void)
{
	struct fa_site *st;

#ifdef FA_UPROBE_HANDLE
	list_for_each_entry(st, &fa_sites, list)
		uprobe_unregister_nosync(st->up, &st->uc);
	uprobe_unregister_sync();
#else
	list_for_each_entry(st, &fa_sites, list)
		uprobe_unregister(st->ff->inode, st->off, &st->uc);	/* synchronous */
#endif
}

static int fa_site_add(struct fa_file *ff, loff_t off)
{
	struct fa_site *st;
	int ret;

	list_for_each_entry(st, &fa_sites, list)
		if (st->ff == ff && st->off == off)
			return 0;
	if (ff->nsites >= FA_MAX_SITES)
		return -ENOSPC;
	st = kzalloc(sizeof(*st), GFP_KERNEL);
	if (!st)
		return -ENOMEM;
	st->ff = ff;
	st->off = off;
	st->uc.handler = fa_cpuid_handler;
	ret = fa_site_register(st);
	if (ret) {
		kfree(st);
		return ret;
	}
	list_add_tail(&st->list, &fa_sites);
	ff->nsites++;
	return 0;
}

static void fa_sites_clear(void)
{
	struct fa_site *st, *tmp;
	struct fa_file *ff, *ftmp;

	mutex_lock(&fa_sites_lock);
	fa_sites_unregister();
	list_for_each_entry_safe(st, tmp, &fa_sites, list) {
		list_del(&st->list);
		kfree(st);
	}
	list_for_each_entry_safe(ff, ftmp, &fa_files, list) {
		list_del(&ff->list);
		xa_destroy(&ff->warm);
		iput(ff->inode);
		kfree(ff->path);
		kfree(ff);
	}
	mutex_unlock(&fa_sites_lock);
}

static int fa_scan_hit(void *ctx, u64 off)
{
	return fa_site_add(ctx, off);
}

/*
 * The cpuid instructions in [start, end) of the file (core/scan.c), read a
 * megabyte at a time with the bytes the check needs on either side.
 * fa_sites_lock held.
 */
static int fa_scan_range(struct fa_file *ff, struct file *file, loff_t start, loff_t end)
{
	const size_t chunk = 1 << 20, cap = chunk + FA_SCAN_BACK + 16;
	struct fa_scan s = {
		.seg_start = start, .done = start, .hit = fa_scan_hit, .ctx = ff,
	};
	u8 *buf = kvmalloc(cap, GFP_KERNEL);
	loff_t from;
	int ret = 0;

	if (!buf)
		return -ENOMEM;
	s.buf = buf;
	for (from = start; from < end && !ret; from += chunk) {
		loff_t to = min_t(loff_t, from + chunk, end);
		loff_t lo = max_t(loff_t, from - FA_SCAN_BACK, start), pos = lo;
		size_t want = min_t(loff_t, to + 16, end) - lo;
		ssize_t have = kernel_read(file, buf, want, &pos);

		if (have != (ssize_t)want) {
			ret = have < 0 ? have : -EIO;
			break;
		}
		s.base = lo;
		s.n = have;
		ret = fa_scan_cpuid(&s, from, to);
		if (!ret && fatal_signal_pending(current))
			ret = -EINTR;
		cond_resched();
	}
	kvfree(buf);
	return ret;
}

/* Find the cpuid instructions in the executable segments of an ELF file. */
static int fa_scan_file(struct fa_file *ff, struct file *file)
{
	struct elf64_hdr eh;
	loff_t pos = 0;
	int i, ret = 0;

	if (kernel_read(file, &eh, sizeof(eh), &pos) != sizeof(eh) ||
	    memcmp(eh.e_ident, ELFMAG, SELFMAG) || eh.e_ident[EI_CLASS] != ELFCLASS64 ||
	    eh.e_machine != EM_X86_64 || eh.e_phentsize != sizeof(struct elf64_phdr) ||
	    eh.e_phnum > 128)
		return -ENOEXEC;
	for (i = 0; i < eh.e_phnum && !ret; i++) {
		struct elf64_phdr ph;

		pos = eh.e_phoff + (loff_t)i * sizeof(ph);
		if (kernel_read(file, &ph, sizeof(ph), &pos) != sizeof(ph))
			return -EIO;
		if (ph.p_type == PT_LOAD && (ph.p_flags & PF_X))
			ret = fa_scan_range(ff, file, ph.p_offset, ph.p_offset + ph.p_filesz);
	}
	return ret;
}

/*
 * A handled process hit an unsupported instruction at ip. Remember the file
 * it belongs to, whether it was AVX, and look for the file's cpuid
 * instructions if that has not been done yet.
 */
static void fa_note_file(unsigned long ip, bool vex)
{
	struct vm_area_struct *vma;
	struct file *file = NULL;
	struct fa_file *ff;
	char *tmp, *path;

	mmap_read_lock(current->mm);
	vma = vma_lookup(current->mm, ip);
	if (vma && vma->vm_file)
		file = get_file(vma->vm_file);
	mmap_read_unlock(current->mm);
	if (!file)
		return;		/* JIT code */

	mutex_lock(&fa_sites_lock);
	ff = fa_file_get(file_inode(file), NULL);
	if (!ff) {
		tmp = kmalloc(PATH_MAX, GFP_KERNEL);
		path = tmp ? file_path(file, tmp, PATH_MAX) : NULL;
		if (!IS_ERR_OR_NULL(path))
			ff = fa_file_get(file_inode(file), path);
		kfree(tmp);
	}
	if (ff) {
		if (vex && !ff->avx) {
			ff->avx = true;
			pr_info("%s uses AVX; CPUID will say so to it\n", ff->path);
		}
		if (autocpuid && !ff->scanned) {
			u64 t = ktime_get_ns();
			int ret = fa_scan_file(ff, file);

			stat_ns_scan += ktime_get_ns() - t;
			if (ret != -EINTR)
				ff->scanned = true;
			stat_scans++;
			pr_info("%s: %d cpuid instructions found%s\n", ff->path, ff->nsites,
				ret ? " (scan incomplete)" : "");
		}
	}
	mutex_unlock(&fa_sites_lock);
	fput(file);
}

/*
 * Written by tools/fakeavx-cpuid, one line per write:
 *   <hex file offset> <path>    a cpuid instruction
 *   scanned <path>              the file needs no scan
 *   avx <path>                  the file uses AVX
 */
static int fa_cpuid_site_set(const char *val, const struct kernel_param *kp)
{
	unsigned long long off = 0;
	struct fa_fid wfid = { 0 }, now;
	struct fa_file *ff;
	struct path path;
	char *line, *name;
	int kind, ret;

	line = kstrdup(val, GFP_KERNEL);
	if (!line)
		return -ENOMEM;
	strim(line);
	name = strchr(line, ' ');
	if (!name) {
		kfree(line);
		return -EINVAL;
	}
	*name++ = 0;
	name = skip_spaces(name);
	if (!strcmp(line, "scanned")) {
		kind = 1;
	} else if (!strcmp(line, "avx")) {
		kind = 2;
	} else if (!strncmp(line, "warm:", 5)) {
		/* warm:OFFSET:INO.SEC.NSEC.SIZE, all hex (fa_sites_show()) */
		unsigned long long ino, sec, nsec, size;

		kind = 3;
		if (sscanf(line + 5, "%llx:%llx.%llx.%llx.%llx", &off, &ino, &sec, &nsec, &size) != 5) {
			ret = -EINVAL;
			goto out;
		}
		wfid = (struct fa_fid){ ino, size, (s64)sec, (u32)nsec };
	} else {
		kind = 0;
		ret = kstrtoull(line, 16, &off);
		if (ret)
			goto out;
	}
	ret = kern_path(name, LOOKUP_FOLLOW, &path);
	if (ret)
		goto out;
	mutex_lock(&fa_sites_lock);
	ff = fa_file_get(d_inode(path.dentry), name);
	if (!ff)
		ret = -EINVAL;
	else if (kind == 1)
		ff->scanned = true;
	else if (kind == 2)
		ff->avx = true;
	else if (kind == 3) {
		now = fa_fid_of(d_inode(path.dentry));
		if (fa_fid_eq(&now, &wfid))
			fa_warm_add(ff, &wfid, off);
		else
			stat_warm_stale++;	/* the file changed since: dropped */
	} else
		ret = fa_site_add(ff, off);
	mutex_unlock(&fa_sites_lock);
	path_put(&path);
out:
	kfree(line);
	return ret;
}

static int fa_cpuid_clear_set(const char *val, const struct kernel_param *kp)
{
	fa_sites_clear();
	return 0;
}

static const struct kernel_param_ops fa_cpuid_site_ops = { .set = fa_cpuid_site_set };
static const struct kernel_param_ops fa_cpuid_clear_ops = { .set = fa_cpuid_clear_set };
module_param_cb(cpuid_site, &fa_cpuid_site_ops, NULL, 0200);
MODULE_PARM_DESC(cpuid_site, "write-only, see tools/fakeavx-cpuid");
module_param_cb(cpuid_clear, &fa_cpuid_clear_ops, NULL, 0200);
MODULE_PARM_DESC(cpuid_clear, "write anything to forget all cpuid sites");

/* /proc/fakeavx/sites: everything known, in the format cpuid_site accepts */
static int fa_sites_show(struct seq_file *m, void *v)
{
	struct fa_file *ff;
	struct fa_site *st;

	mutex_lock(&fa_sites_lock);
	list_for_each_entry(ff, &fa_files, list) {
		if (ff->scanned)
			seq_printf(m, "scanned %s\n", ff->path);
		if (ff->avx)
			seq_printf(m, "avx %s\n", ff->path);
	}
	list_for_each_entry(st, &fa_sites, list)
		seq_printf(m, "%llx %s\n", (unsigned long long)st->off, st->ff->path);
	list_for_each_entry(ff, &fa_files, list) {
		unsigned long idx;
		void *entry;

		xa_for_each(&ff->warm, idx, entry)
			seq_printf(m, "warm:%lx:%llx.%llx.%x.%llx %s\n", idx,
				   (unsigned long long)ff->warm_fid.ino,
				   (unsigned long long)ff->warm_fid.sec, ff->warm_fid.nsec,
				   (unsigned long long)ff->warm_fid.size, ff->path);
	}
	mutex_unlock(&fa_sites_lock);
	return 0;
}

static int fa_sites_open(struct inode *inode, struct file *file)
{
	return single_open(file, fa_sites_show, NULL);
}

static const struct proc_ops fa_sites_proc_ops = {
	.proc_open = fa_sites_open,
	.proc_read = seq_read,
	.proc_lseek = seq_lseek,
	.proc_release = single_release,
};

/* ------------------------------------------------------------------ */

static int __init fa_init(void)
{
	int ret;

	if (!boot_cpu_has(X86_FEATURE_SSSE3)) {
		pr_err("this CPU has no SSSE3; Core 2 or later is required\n");
		return -ENODEV;
	}
	no_sse41 = !boot_cpu_has(X86_FEATURE_XMM4_1);
	if (boot_cpu_has(X86_FEATURE_AVX) && !force) {
		pr_err("this CPU already supports AVX\n");
		return -ENODEV;
	}
	if (boot_cpu_has(X86_FEATURE_OSXSAVE))
		pr_warn("XSAVE is enabled, so XGETBV cannot be intercepted; boot with \"noxsave\" if programs fail to detect AVX\n");

	fa_wq = alloc_workqueue("fakeavx", WQ_UNBOUND, 0);
	if (!fa_wq)
		return -ENOMEM;
	fa_proc_dir = proc_mkdir("fakeavx", NULL);
	if (fa_proc_dir) {
		proc_create("sites", 0444, fa_proc_dir, &fa_sites_proc_ops);
		proc_create("unpatched", 0444, fa_proc_dir, &fa_unp_proc_ops);
	}
	ret = register_kprobe(&fa_kp_new);
	if (ret) {
		pr_err("cannot hook wake_up_new_task: %d\n", ret);
		goto err_wq;
	}
	ret = register_kprobe(&fa_kp_exit);
	if (ret) {
		pr_err("cannot hook do_exit: %d\n", ret);
		goto err_kp;
	}
	ret = register_die_notifier(&fa_nb);
	if (ret)
		goto err_kp2;
	pr_info("loaded (policy=%d patch=%d, host has %s)\n", policy, patch,
		no_sse41 ? "SSSE3: SSE4.1 is emulated too" : "SSE4.1");
	return 0;

err_kp2:
	unregister_kprobe(&fa_kp_exit);
err_kp:
	unregister_kprobe(&fa_kp_new);
err_wq:
	proc_remove(fa_proc_dir);
	destroy_workqueue(fa_wq);
	return ret;
}

static void __exit fa_exit(void)
{
	struct fa_mm *fm;
	int bkt;

	proc_remove(fa_proc_dir);
	fa_sites_clear();
	unregister_die_notifier(&fa_nb);
	do {
		synchronize_rcu();
		while (atomic_read(&fa_inflight))
			msleep(10);
		synchronize_rcu();
	} while (atomic_read(&fa_inflight));
	unregister_kprobe(&fa_kp_new);
	unregister_kprobe(&fa_kp_exit);

	for (;;) {
		struct fa_mm *victim = NULL;

		spin_lock(&fa_mms_lock);
		hash_for_each(fa_mms, bkt, fm, node) {
			/* if already dead, its free_work is queued */
			if (!test_and_set_bit(0, &fm->dead)) {
				hash_del_rcu(&fm->node);
				victim = fm;
				break;
			}
		}
		spin_unlock(&fa_mms_lock);
		if (!victim)
			break;
		fa_mm_free(victim);
	}
	destroy_workqueue(fa_wq);
	pr_info("unloaded; processes that were using it will now get SIGILL\n");
}

module_init(fa_init);
module_exit(fa_exit);
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("AVX/AVX2/POPCNT for pre-AVX CPUs by translation to SSE4.1");
