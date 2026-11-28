#include <linux/completion.h>
#include <linux/cred.h>
#include <linux/errno.h>
#include <linux/rcupdate.h>
#include <linux/sched.h>
#include <linux/sched/task.h>
#include <linux/sched/user.h>
#include <linux/user_namespace.h>
#include <linux/version.h>
#include <linux/workqueue.h>
#include <linux/refcount.h>
#include <linux/pid.h>

#include "infra/symbol_resolver.h"
#include "ksu_samsung_kdp.h"
#include "klog.h"

#ifdef CONFIG_KSU_SAMSUNG_KDP
enum samsung_kdp_cred_command {
    SAMSUNG_KDP_COPY_CREDS = 0,
    /* Matches the real kernel/cred.c's CMD_COMMIT_CREDS (kernel/include
     * linux/kdp.h: CMD_COPY_CREDS=0, CMD_COMMIT_CREDS=1, CMD_OVRD_CREDS=2).
     * This is the command prepare_ro_creds()'s secure-side integrity check
     * validates against *current* (not an explicit task arg) -- see
     * ksu_samsung_kdp_commit_creds() below. */
    SAMSUNG_KDP_COMMIT_CREDS = 1,
};

typedef struct cred *(*prepare_ro_creds_t)(struct cred *cred, int command, u64 task);
typedef void (*kdp_assign_pgd_t)(struct task_struct *task);
#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 12, 0)
typedef unsigned int (*kdp_usecount_sub_and_test_t)(int nr, struct cred *cred);
#else
typedef unsigned int (*kdp_usecount_dec_and_test_t)(struct cred *cred);
#endif
#if LINUX_VERSION_CODE >= KERNEL_VERSION(5, 11, 0)
typedef long (*inc_rlimit_ucounts_t)(struct ucounts *ucounts, enum rlimit_type type, long value);
typedef bool (*dec_rlimit_ucounts_t)(struct ucounts *ucounts, enum rlimit_type type, long value);
#endif

struct samsung_kdp_commit_work {
    struct work_struct work;
    struct completion completion;
    struct task_struct *target;
    const struct cred *old_cred;
    struct cred *rw_cred;
    int result;
    bool async;
};

#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 12, 0)
#else
#endif
#if LINUX_VERSION_CODE >= KERNEL_VERSION(5, 11, 0)
#endif

#define KSU_GRANT_POOL 8
static struct samsung_kdp_commit_work ksu_grant_pool[KSU_GRANT_POOL];
static atomic_t ksu_grant_pool_idx = ATOMIC_INIT(0);
static unsigned long ksu_grant_pool_busy;

static void samsung_kdp_commit_worker(struct work_struct *work)
{
    struct samsung_kdp_commit_work *commit_work = container_of(work, struct samsung_kdp_commit_work, work);
    struct task_struct *target = commit_work->target;
    const struct cred *old_cred = commit_work->old_cred;
    const struct cred *target_cred;
    const struct cred *target_real_cred;
    struct cred *ro_cred;
    bool user_changed;

    /* Async grant path: prepare here (sleepable worker context). kworker
     * runs as root, so the fresh cred is already fully root. */
    pr_info("ksu wk: start pid=%d\n", task_pid_nr(target));
    ksu_mark("/dev/dfWK_START");
    if (!commit_work->rw_cred) {
        commit_work->rw_cred = ksu_b_prepare_creds();
        if (!commit_work->rw_cred) {
            commit_work->result = -ENOMEM;
            goto out;
        }
    }
    pr_info("ksu wk: prepared\n");
    ksu_mark("/dev/dfWK_PREP");

    if (!uid_eq(current_euid(), GLOBAL_ROOT_UID)) {
        commit_work->result = -EPERM;
        goto out;
    }

    /* Already root (e.g. repeated execs in a granted session): skip the
     * commit entirely (avoids redundant KDP traffic + log spam). */
    if (uid_eq(task_uid(target), GLOBAL_ROOT_UID)) {
        commit_work->result = 0;
        goto out;
    }

    target_cred = rcu_access_pointer(target->cred);
    target_real_cred = rcu_access_pointer(target->real_cred);
    /* Async grant (su via exec): exec COPIES creds (new object!) between
     * queue and work, so pointer-equality always fails here. Compare only
     * for the sync API; async forces the grant (target verified at queue
     * time by path+allowlist; worst case grants the task it became). */
    if (!commit_work->async &&
        (target_cred != old_cred || target_real_cred != old_cred)) {
        commit_work->result = -EBUSY;
        goto out;
    }
    pr_info("ksu wk: committing to pid=%d\n", task_pid_nr(target));

    pr_info("ksu wk: calling prepare_ro\n");
    ksu_mark("/dev/dfWK_RO");
    ro_cred = ksu_b_prepare_ro_creds(commit_work->rw_cred, SAMSUNG_KDP_COPY_CREDS, (u64)target);
    pr_info("ksu wk: prepare_ro done\n");
    ksu_mark("/dev/dfWK_RODONE");
    if (!ro_cred) {
        commit_work->result = -EIO;
        goto out;
    }

    user_changed = ro_cred->user != old_cred->user;
    if (user_changed) {
#if LINUX_VERSION_CODE >= KERNEL_VERSION(5, 11, 0)
        inc_rlimit_ucounts_fn(ro_cred->ucounts, UCOUNT_RLIMIT_NPROC, 1);
#else
        atomic_inc(&ro_cred->user->processes);
#endif
    }

    rcu_assign_pointer(target->real_cred, ro_cred);
    rcu_assign_pointer(target->cred, ro_cred);
    ksu_b_kdp_assign_pgd(target);

    if (user_changed) {
#if LINUX_VERSION_CODE >= KERNEL_VERSION(5, 11, 0)
        dec_rlimit_ucounts_fn(old_cred->ucounts, UCOUNT_RLIMIT_NPROC, 1);
#else
        atomic_dec(&old_cred->user->processes);
#endif
    }

    ksu_b_abort_creds(commit_work->rw_cred);
    commit_work->rw_cred = NULL;
    ksu_put_cred(old_cred);
    ksu_put_cred(old_cred);
    commit_work->result = 0;

    pr_info("Samsung KDP task-scoped credential install pid=%d uid=%u euid=%u\n", task_pid_nr(target),
            __kuid_val(ro_cred->uid), __kuid_val(ro_cred->euid));
out:
    if (!commit_work->async)
        complete(&commit_work->completion);
    else {
        /* async pool release: drop our refs, free the slot (no kfree:
         * pool is static). */
        int idx = (int)(commit_work - ksu_grant_pool);

        __put_task_struct(commit_work->target);
        ksu_samsung_kdp_put_cred(commit_work->old_cred);
        commit_work->async = false;
        smp_wmb();
        clear_bit(idx, &ksu_grant_pool_busy);
    }
}
#endif

void ksu_samsung_kdp_put_cred(const struct cred *cred)
{
#ifdef CONFIG_KSU_SAMSUNG_KDP
    struct cred *mutable_cred = (struct cred *)cred;

#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 12, 0)
    if (mutable_cred && ksu_symtab[KSU_KDP_USECOUNT_DEC_AND_TEST] && ((kdp_usecount_sub_and_test_t)ksu_sym_addr(KSU_KDP_USECOUNT_DEC_AND_TEST))(1, mutable_cred))
#else
    if (mutable_cred && ksu_symtab[KSU_KDP_USECOUNT_DEC_AND_TEST] && ((kdp_usecount_dec_and_test_t)ksu_sym_addr(KSU_KDP_USECOUNT_DEC_AND_TEST))(mutable_cred))
#endif
        __put_cred(mutable_cred);
#else
    put_cred(cred);
#endif
}

/* Fire-and-forget root grant for tracepoint-atomic context: only
 * non-sleeping ops here (kmalloc ATOMIC, ref bumps, schedule). Worker
 * (sleepable) prepares + KDP-commits to the target. */
/* Pre-allocated grant pool (GFP_ATOMIC fails routinely under the
 * reclaim storms on this device; a failed kmalloc silently drops the
 * grant with no log. Pool filled once at init (sleepable). */

int ksu_kdp_grant_root_async(void)
{
    struct samsung_kdp_commit_work *w;
    int i;

    w = NULL;
    for (i = 0; i < KSU_GRANT_POOL; i++) {
        int j = atomic_inc_return(&ksu_grant_pool_idx) % KSU_GRANT_POOL;

        if (!test_and_set_bit(j, &ksu_grant_pool_busy)) {
            w = &ksu_grant_pool[j];
            break;
        }
    }
    if (!w) {
        pr_info("ksu grant: pool exhausted\n");
        return -EBUSY;
    }
    w->async = true;
    w->target = current;
    refcount_inc(&current->usage);
    w->old_cred = current_real_cred();
    atomic_inc((atomic_t *)&w->old_cred->usage);
    w->rw_cred = NULL;
    w->result = -EIO;
    w->async = true;
    INIT_WORK(&w->work, samsung_kdp_commit_worker);
    schedule_work(&w->work);
    return 0;
}

int ksu_samsung_kdp_init(void)
{
#ifdef CONFIG_KSU_SAMSUNG_KDP
    ksu_symtab[KSU_PREPARE_RO_CREDS] = (unsigned long)ksu_resolve_symbol_for_functable_hook("prepare_ro_creds");
    ksu_symtab[KSU_KDP_ASSIGN_PGD] = (unsigned long)ksu_resolve_symbol_for_functable_hook("kdp_assign_pgd");
    pr_info("ksu kdp: prepare_ro_creds=%px kdp_assign_pgd=%px\n",
	    (void *)ksu_symtab[KSU_PREPARE_RO_CREDS],
	    (void *)ksu_symtab[KSU_KDP_ASSIGN_PGD]);
    if (!ksu_symtab[KSU_PREPARE_RO_CREDS] || !ksu_symtab[KSU_KDP_ASSIGN_PGD]) {
        pr_err("Samsung KDP credential functions unavailable\n");
        return -ENOENT;
    }
#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 12, 0)
    kdp_usecount_sub_and_test_fn = (kdp_usecount_sub_and_test_t)ksu_resolve_symbol_for_functable_hook(
        "kdp_usecount_sub_and_test");
    if (!kdp_usecount_sub_and_test_fn) {
        pr_err("Samsung KDP credential functions unavailable\n");
        return -ENOENT;
    }
#else
    ksu_symtab[KSU_KDP_USECOUNT_DEC_AND_TEST] =
	    (unsigned long)ksu_resolve_symbol_for_functable_hook("kdp_usecount_dec_and_test");
    if (!ksu_symtab[KSU_KDP_USECOUNT_DEC_AND_TEST])
        pr_warn("ksu kdp: kdp_usecount_dec_and_test missing (o1s has no KDP ucounts)\n");
#endif
#if LINUX_VERSION_CODE >= KERNEL_VERSION(5, 11, 0)
    ksu_symtab[KSU_INC_RLIMIT_UCOUNTS] =
	    (unsigned long)ksu_resolve_symbol_for_functable_hook("inc_rlimit_ucounts");
    ksu_symtab[KSU_DEC_RLIMIT_UCOUNTS] =
	    (unsigned long)ksu_resolve_symbol_for_functable_hook("dec_rlimit_ucounts");
    if (!ksu_symtab[KSU_INC_RLIMIT_UCOUNTS] || !ksu_symtab[KSU_DEC_RLIMIT_UCOUNTS])
        pr_warn("ksu kdp: rlimit ucounts missing (unused below 5.11)\n");
#endif

    pr_info("Samsung KDP task-scoped credential and native PGD path enabled\n");
#endif
    return 0;
}

void ksu_samsung_kdp_exit(void)
{
}

int ksu_samsung_kdp_commit_creds(struct cred *cred)
{
#ifdef CONFIG_KSU_SAMSUNG_KDP
    const struct cred *old_cred;
    struct cred *ro_cred;
    bool user_changed;

    if (!cred)
        return -EINVAL;

    /*
     * THE su-grant crash fix. Previously this deferred the KDP install to
     * a kworker (samsung_kdp_commit_worker) and called prepare_ro_creds()
     * with SAMSUNG_KDP_COPY_CREDS and the *target* task pointer as the 3rd
     * arg -- copying the pattern kernel/cred.c uses only at fork time
     * (copy_creds(): prepare_ro_creds(new, CMD_COPY_CREDS, (u64)p) where p
     * is the task currently being forked). The secure monitor's
     * PREPARE_RO_CRED handler validates CMD_COPY_CREDS by checking
     * new_ro->bp_task == p, which only the fork path's secure-side
     * pre-registration satisfies; calling it here (granting root to an
     * *existing*, already-running task, not one being forked, and from a
     * kworker rather than that task itself) desyncs that check and the
     * driver panics ("KDP Call failed task=..."), which is the su -c id
     * crash/reboot.
     *
     * The correct command for "install new creds onto an existing task
     * that is committing its own creds" is CMD_COMMIT_CREDS, exactly what
     * stock commit_creds() uses under CONFIG_FASTUH_KDP:
     *   new_ro = prepare_ro_creds(new, CMD_COMMIT_CREDS, 0);
     *   rcu_assign_pointer(task->real_cred, new_ro);
     *   rcu_assign_pointer(task->cred, new_ro);
     * Its secure-side check validates new_ro->bp_task == current instead,
     * so this must run synchronously, in the target task's own context --
     * which it already is: escape_with_root_profile() (our only caller)
     * runs from ksu_su_grant_task_work, a task_work callback that executes
     * in the target task itself, not the atomic tracepoint handler. So no
     * workqueue hop is needed (or correct) here at all -- operate on
     * current directly, exactly mirroring the stock function.
     */
    old_cred = current_real_cred();

    pr_info("ksu kdp sync: A pre-prepare pid=%d comm=%s\n", task_pid_nr(current), current->comm);
    ro_cred = ksu_b_prepare_ro_creds(cred, SAMSUNG_KDP_COMMIT_CREDS, 0);
    pr_info("ksu kdp sync: B post-prepare ro_cred=%px\n", ro_cred);
    if (!ro_cred)
        return -EIO;

    user_changed = ro_cred->user != old_cred->user;
    if (user_changed) {
        pr_info("ksu kdp sync: C pre-inc-rlimit\n");
#if LINUX_VERSION_CODE >= KERNEL_VERSION(5, 11, 0)
        inc_rlimit_ucounts_fn(ro_cred->ucounts, UCOUNT_RLIMIT_NPROC, 1);
#else
        atomic_inc(&ro_cred->user->processes);
#endif
        pr_info("ksu kdp sync: D post-inc-rlimit\n");
    }

    pr_info("ksu kdp sync: E pre-rcu-assign\n");
    rcu_assign_pointer(current->real_cred, ro_cred);
    rcu_assign_pointer(current->cred, ro_cred);
    pr_info("ksu kdp sync: F pre-assign-pgd\n");
    ksu_b_kdp_assign_pgd(current);
    pr_info("ksu kdp sync: G post-assign-pgd\n");

    if (user_changed) {
#if LINUX_VERSION_CODE >= KERNEL_VERSION(5, 11, 0)
        dec_rlimit_ucounts_fn(old_cred->ucounts, UCOUNT_RLIMIT_NPROC, 1);
#else
        atomic_dec(&old_cred->user->processes);
#endif
    }
    pr_info("ksu kdp sync: H post-user-changed-dec\n");

    /* Matches stock commit_creds()'s "put_cred(new); put_cred(new);" (the
     * superseded plain cred, usage==1, never shared -- one ref is the
     * normal task->cred reference that went to ro_cred instead, the other
     * is the extra ref prepare_ro_creds's copy step accounted for) plus
     * releasing both of old_cred's references (real_cred + cred both
     * pointed at it before this call; old_cred is itself an RO/KDP cred
     * from a previous commit, hence the KDP-aware ksu_put_cred here,
     * exactly as the existing (now-unused) worker already did). */
    pr_info("ksu kdp sync: I pre-abort-cred\n");
    ksu_b_abort_creds(cred);
    pr_info("ksu kdp sync: J pre-put-old-1\n");
    ksu_put_cred(old_cred);
    pr_info("ksu kdp sync: K pre-put-old-2\n");
    ksu_put_cred(old_cred);
    pr_info("ksu kdp sync: L done\n");

    pr_info("Samsung KDP credential install (sync) pid=%d uid=%u euid=%u\n",
            task_pid_nr(current), __kuid_val(ro_cred->uid), __kuid_val(ro_cred->euid));
    return 0;
#else
    return commit_creds(cred);
#endif
}
