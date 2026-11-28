#include <linux/capability.h>
#include <linux/cred.h>
#include <linux/sched.h>
#include <linux/sched/user.h>
#include <linux/sched/signal.h>
#include <linux/seccomp.h>
#include <linux/slab.h>
#include <linux/thread_info.h>
#include <linux/uidgid.h>
#include <linux/version.h>

#include "policy/allowlist.h"
#include "policy/app_profile.h"
#include "klog.h" // IWYU pragma: keep
#include "selinux/selinux.h"
#include "infra/su_mount_ns.h"
#include "hook/tp_marker.h"
#include "compat/samsung_defex.h"
#include "ksu_samsung_kdp.h"
#include "infra/symbol_resolver.h"
/* put_group_info() is a cred.h macro calling trimmed groups_free. */
#undef put_group_info
static inline void ksu_put_group_info(struct group_info *gi)
{
	if (atomic_dec_and_test(&gi->usage))
		ksu_b_groups_free(gi);
}
#define put_group_info ksu_put_group_info

#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 7, 0)
static struct group_info root_groups = { .usage = REFCOUNT_INIT(2) };
#else
static struct group_info root_groups = { .usage = ATOMIC_INIT(2) };
#endif

void setup_groups(struct root_profile *profile, struct cred *cred)
{
    if (profile->groups_count > KSU_MAX_GROUPS) {
        pr_warn("Failed to setgroups, too large group: %d!\n", profile->uid);
        return;
    }

    if (profile->groups_count == 1 && profile->groups[0] == 0) {
        // setgroup to root and return early.
        if (cred->group_info)
            put_group_info(cred->group_info);
        cred->group_info = get_group_info(&root_groups);
        return;
    }

    u32 ngroups = profile->groups_count;
    struct group_info *group_info = ksu_b_groups_alloc(ngroups);
    if (!group_info) {
        pr_warn("Failed to setgroups, ENOMEM for: %d\n", profile->uid);
        return;
    }

    int i;
    for (i = 0; i < ngroups; i++) {
        gid_t gid = profile->groups[i];
        kgid_t kgid = make_kgid(current_user_ns(), gid);
        if (!gid_valid(kgid)) {
            pr_warn("Failed to setgroups, invalid gid: %d\n", gid);
            put_group_info(group_info);
            return;
        }
        group_info->gid[i] = kgid;
    }

    ksu_b_groups_sort(group_info);
    ksu_b_set_groups(cred, group_info);
    put_group_info(group_info);
}

#ifndef CONFIG_KSU_S21_54
void seccomp_filter_release(struct task_struct *tsk);
#endif

static void disable_seccomp(void)
{
    struct task_struct *fake;

    fake = kmalloc(sizeof(*fake), GFP_KERNEL);
    if (!fake) {
        pr_warn("failed to alloc fake task_struct\n");
        return;
    }

    // Refer to kernel/seccomp.c: seccomp_set_mode_strict
    // When disabling Seccomp, ensure that current->sighand->siglock is held during the operation.
    spin_lock_irq(&current->sighand->siglock);
    // disable seccomp
#if defined(CONFIG_GENERIC_ENTRY) && LINUX_VERSION_CODE >= KERNEL_VERSION(5, 11, 0)
    clear_syscall_work(SECCOMP);
#else
    clear_thread_flag(TIF_SECCOMP);
#endif

    memcpy(fake, current, sizeof(*fake));

    current->seccomp.mode = 0;
    current->seccomp.filter = NULL;
#ifndef CONFIG_KSU_S21_54
    atomic_set(&current->seccomp.filter_count, 0);
#endif
    spin_unlock_irq(&current->sighand->siglock);

#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 11, 0)
    // https://github.com/torvalds/linux/commit/bfafe5efa9754ebc991750da0bcca2a6694f3ed3#diff-45eb79a57536d8eccfc1436932f093eb5c0b60d9361c39edb46581ad313e8987R576-R577
    fake->flags |= PF_EXITING;
#elif LINUX_VERSION_CODE >= KERNEL_VERSION(5, 11, 0)
    // https://github.com/torvalds/linux/commit/0d8315dddd2899f519fe1ca3d4d5cdaf44ea421e#diff-45eb79a57536d8eccfc1436932f093eb5c0b60d9361c39edb46581ad313e8987R556-R558
    fake->sighand = NULL;
#endif

#ifdef CONFIG_KSU_S21_54
    /* Samsung 5.4 owns one usage reference per attached task. The saved
     * filter is detached above; release that reference with its native API.
     */
    ksu_b_put_seccomp_filter(fake);
#else
    seccomp_filter_release(fake);
#endif
    kfree(fake);
}

int escape_with_root_profile(void)
{
    int ret = 0;
    uid_t app_uid;
    struct cred *cred;
    struct task_struct *p = current;
    struct task_struct *t;
    struct root_profile *profile = NULL;

    cred = ksu_b_prepare_creds();
    if (!cred) {
        pr_warn("prepare_creds failed!\n");
        return -ENOMEM;
    }

    /* original (pre-escape) caller uid: drives the auto app-dir
     * DEFEX whitelist injected at grant time */
    app_uid = cred->uid.val;

    if (cred->euid.val == 0) {
        pr_warn("Already root, don't escape!\n");
        goto out_abort_creds;
    }

    if (test_thread_flag(TIF_KSU_DISABLE_ESCAPE_WITH_ROOT)) {
        pr_warn("TIF_KSU_DISABLE_ESCAPE_WITH_ROOT found, don't escape!\n");
        goto out_abort_creds;
    }

    profile = ksu_get_root_profile(cred->uid.val);

    /* CAPS-ONLY GRANT (p3q HARD-ROOTED BY RKP): on this Samsung locked-BL build
     * (SM-G998U, G998USQSJHZB1), the FastUH/RKP hypervisor silently resets the
     * device whenever a non-privileged task's cred is committed with uid=0, via
     * ANY path -- CMD_COMMIT_CREDS from current (BISECTX), CMD_COMMIT_CREDS
     * after DEFEX pre-sync + CRED_FLAGS_PROOT (BISECTY), and CMD_COPY_CREDS
     * from a kworker uid-0 context targeting the shell (BISECTAA) all reset
     * within ~50ms of the commit. uid=2001 (lateral uid change) is safe, and
     * caps-only commits with uid unchanged (cap_effective = all-ones) are safe
     * and ACTUALLY work (CAP_DAC_READ_SEARCH verified reading /data/misc/credstore
     * owned by credstore:credstore mode 0700 from a uid=2000 process).
     * Therefore: keep uid/gid at pre-grant values, elevate via caps only. All
     * capability-gated and CAP_DAC_OVERRIDE/CAP_SYS_ADMIN-gated operations
     * work; root detectors that check geteuid()==0 will see 2000. See
     * memory/caps-only-grant-works.md and memory/uid0-reboot-is-hypervisor.md
     * for the full bisection and the three memory files it references. */
    cred->securebits = 0;

    BUILD_BUG_ON(sizeof(profile->capabilities.effective) != sizeof(kernel_cap_t));

    /* Caps-only grant: uid stays at caller value, so no cred->user /
     * cred->ucounts swap is needed (commit_creds's RLIMIT_NPROC accounting
     * only moves when user changes). Keeping the existing user keeps the
     * accounting consistent with reality (the task's real owner uid).
     *
     * Capability sets: honor the profile's mask. On this device, a profile
     * whose capability mask equals all-ones gives the broadest Linux-side
     * root equivalence that the hypervisor permits (see caps-only-grant-works
     * memory for the verification). */
    memcpy(&cred->cap_effective, &profile->capabilities.effective, sizeof(cred->cap_effective));
    memcpy(&cred->cap_permitted, &profile->capabilities.effective, sizeof(cred->cap_permitted));
    memcpy(&cred->cap_bset, &profile->capabilities.effective, sizeof(cred->cap_bset));
    memcpy(&cred->cap_inheritable, &profile->capabilities.effective, sizeof(cred->cap_inheritable));
    cred->cap_ambient = cred->cap_effective;

    setup_groups(profile, cred);
    setup_selinux(profile->selinux_domain, cred);

    ret = ksu_samsung_kdp_commit_creds(cred);
    if (ret) {
        pr_err("Samsung KDP credential install failed: %d\n", ret);
        goto out_abort_creds;
    }
    /* DEFEX sync + auto app-dir whitelist (pre-escape uid) */
    ksu_dp_inject_app_dir(app_uid);
    ksu_samsung_defex_sync_current();

    disable_seccomp();

    if (profile->flags & FLAG_KSU_NO_NEW_PRIVS) {
        set_thread_flag(TIF_KSU_DISABLE_ESCAPE_WITH_ROOT);
    }

    for_each_thread (p, t) {
        ksu_set_task_tracepoint_flag(t);
    }

    setup_mount_ns(profile->namespaces);
    ksu_put_root_profile(profile);
    return 0;

out_abort_creds:
    if (profile)
        ksu_put_root_profile(profile);
    ksu_b_abort_creds(cred);
    return ret;
}

void escape_to_root_for_init(void)
{
    struct cred *cred = ksu_b_prepare_creds();
    if (!cred) {
        pr_err("Failed to prepare init's creds!\n");
        return;
    }

    setup_selinux(KERNEL_SU_CONTEXT, cred);
    ksu_b_commit_creds(cred);
    ksu_samsung_defex_sync_current();
}
