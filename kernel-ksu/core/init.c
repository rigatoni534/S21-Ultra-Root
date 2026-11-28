#include <linux/export.h>
#include <linux/fs.h>
#include <linux/kobject.h>
#include <linux/module.h>
#include <linux/rcupdate.h>
#include <linux/sched.h>
#include <linux/workqueue.h>
#include <linux/moduleparam.h>

#include "policy/allowlist.h"
#include "feature/kernel_umount.h"
#include "ksu_samsung_kdp.h"
#include "policy/app_profile.h"
#include "policy/feature.h"
#include "klog.h" // IWYU pragma: keep
#include "manager/manager_observer.h"
#include "manager/throne_tracker.h"
#include "hook/syscall_hook_manager.h"
#include "hook/lsm_hook.h"
#include "runtime/ksud.h"
#include "runtime/ksud_boot.h"
#include "feature/sulog.h"
#include "supercall/supercall.h"
#include "ksu.h"
#include "infra/file_wrapper.h"
#include "selinux/selinux.h"
#include "hook/syscall_hook.h"
#include "feature/adb_root.h"
#include "feature/selinux_hide.h"
#include "infra/symbol_resolver.h"
#include "compat/samsung_defex.h"
#include "compat/mount_ns_54.h"
#include "feature/sucompat.h"

#ifdef CONFIG_KSU_S21_54
/* Module-local SELinux "ss" caches (see compat/ss/, compat/s21_54.h). */
extern void ksu_s21_hashtab_cache_init(void);
extern void ksu_s21_ebitmap_cache_init(void);
extern void ksu_s21_avtab_cache_init(void);
#endif

#if defined(__x86_64__)
#include <asm/cpufeature.h>
#include <linux/version.h>
#ifndef X86_FEATURE_INDIRECT_SAFE
#error "FATAL: Your kernel is missing the indirect syscall bypass patches!"
#endif
#endif

// workaround for A12-5.10 kernel
// Some third-party kernel (e.g. linegaeOS) uses wrong toolchain, which supports
// CC_HAVE_STACKPROTECTOR_SYSREG while gki's toolchain doesn't.
// Therefore, ksu lkm, which uses gki toolchain, requires this __stack_chk_guard,
// while those third-party kernel can't provide.
// Thus, we manually provide it instead of using kernel's
#if defined(CONFIG_STACKPROTECTOR) &&                                                                                  \
    (defined(CONFIG_ARM64) && defined(MODULE) && !defined(CONFIG_STACKPROTECTOR_PER_TASK))
#include <linux/stackprotector.h>
#include <linux/random.h>
unsigned long __stack_chk_guard __ro_after_init __attribute__((visibility("hidden")));

__attribute__((no_stack_protector)) void __init ksu_setup_stack_chk_guard()
{
    unsigned long canary;

    /* Try to get a semi random initial value. */
    get_random_bytes(&canary, sizeof(canary));
    canary ^= LINUX_VERSION_CODE;
    canary &= CANARY_MASK;
    __stack_chk_guard = canary;
}

__attribute__((naked)) int __init kernelsu_init_early(void)
{
    asm("mov x19, x30;\n"
        "bl ksu_setup_stack_chk_guard;\n"
        "mov x30, x19;\n"
        "b kernelsu_init;\n");
}
#define NEED_OWN_STACKPROTECTOR 1
#else
#define NEED_OWN_STACKPROTECTOR 0
#endif

struct cred *ksu_cred;
bool ksu_late_loaded;

#ifdef CONFIG_KSU_DEBUG
bool allow_shell = true;
#else
bool allow_shell = false;
#endif
module_param(allow_shell, bool, 0);

bool ksu_no_custom_rc = false;
module_param_named(norc, ksu_no_custom_rc, bool, 0);

/* RKP bisect: skip ALL kprobe/kretprobe text-patching when set.
 * insmod kko.ko nokprobe=1 — tracepoint/dispatcher hooks stay. */
bool ksu_no_kprobe = false;
module_param_named(nokprobe, ksu_no_kprobe, bool, 0);

/* Policy-bisect: skip live policy publish (snapshot/rules compute only).
 * insmod kko.ko nopolicy=1 — tests whether our published policy wedges AVC. */
bool ksu_no_policy = false;
module_param_named(nopolicy, ksu_no_policy, bool, 0);

/* CONFIG_RANDOMIZE_BASE=y on this device: kallsyms_lookup_name's address
 * moves every boot, so infra/symbol_resolver.c's ksu_scan_kln() brute-force
 * scans kernel text for it (there's no exported symbol to link against).
 * That scan is a real risk on its own (see HANDOFF.md). The caller (our
 * insmod driver script) can instead read THIS boot's live /proc/kallsyms
 * for "kallsyms_lookup_name" and pass the address straight in here,
 * skipping the in-kernel scan entirely:
 *   insmod kko.ko kln_addr=0x<addr-from-proc-kallsyms> ...
 * Leave at 0 (default) to fall back to the scan. */
unsigned long ksu_kln_addr_param = 0;
module_param_named(kln_addr, ksu_kln_addr_param, ulong, 0);

int __init kernelsu_init(void)
{
    int ret;

#if defined(__x86_64__)
    // If the kernel has the hardening patch, X86_FEATURE_INDIRECT_SAFE must be set
    if (!boot_cpu_has(X86_FEATURE_INDIRECT_SAFE)) {
        pr_alert("*************************************************************");
        pr_alert("**     NOTICE NOTICE NOTICE NOTICE NOTICE NOTICE NOTICE    **");
        pr_alert("**                                                         **");
        pr_alert("**        X86_FEATURE_INDIRECT_SAFE is not enabled!        **");
        pr_alert("**      KernelSU will abort initialization to prevent      **");
        pr_alert("**                     kernel panic.                       **");
        pr_alert("**                                                         **");
        pr_alert("**     NOTICE NOTICE NOTICE NOTICE NOTICE NOTICE NOTICE    **");
        pr_alert("*************************************************************");
        return -ENOSYS;
    }
#endif

#ifdef MODULE
    ksu_late_loaded = (current->pid != 1);
#else
    ksu_late_loaded = false;
#endif

#ifdef CONFIG_KSU_DEBUG
    pr_alert("*************************************************************");
    pr_alert("**     NOTICE NOTICE NOTICE NOTICE NOTICE NOTICE NOTICE    **");
    pr_alert("**                                                         **");
    pr_alert("**         You are running KernelSU in DEBUG mode          **");
    pr_alert("**                                                         **");
    pr_alert("**     NOTICE NOTICE NOTICE NOTICE NOTICE NOTICE NOTICE    **");
    pr_alert("*************************************************************");
#endif
    if (allow_shell) {
        pr_alert("shell is allowed at init!");
    }

#ifdef CONFIG_KSU_SAMSUNG_KDP
    pr_info("Samsung KDP credential reference handling enabled\n");
#endif

    if (ksu_init_symbol_resolver())
        return -ENODEV;
    pr_info("ksu phase: resolver done (before blob_sizes)\n");
#ifdef KSU_BISECT_SKIP_BLOB_SIZES
    /* BISECTION round 5 (see HANDOFF.md): round 4 (SKIP_AFTER_RESOLVER, which
     * runs resolver AND blob_sizes) STILL crashed, narrowing to just these
     * two calls. This isolates resolver alone: ksu_sync_blob_sizes() does a
     * raw memcpy from a kallsyms-resolved kernel address
     * (selinux.c: ksu_sync_blob_sizes) -- a strong suspect since it's the
     * only one of the two that touches live kernel memory beyond a lookup. */
    pr_info("ksu phase: KSU_BISECT_SKIP_BLOB_SIZES set, returning before ksu_sync_blob_sizes\n");
    return 0;
#endif
    ksu_sync_blob_sizes();
    pr_info("ksu phase: resolver+blob done\n");
#ifdef KSU_BISECT_SKIP_AFTER_RESOLVER
    /* BISECTION round 4 (see HANDOFF.md): round 3 (SKIP_AFTER_KDP) STILL
     * crashed, narrowing to just {resolver, blob_sizes, kdp_init}. This
     * splits the last candidates: resolver+blob_sizes alone vs kdp_init. */
    pr_info("ksu phase: KSU_BISECT_SKIP_AFTER_RESOLVER set, returning before samsung_kdp_init\n");
    return 0;
#endif
    ret = ksu_samsung_kdp_init();
    if (ret)
        return ret;
    pr_info("ksu phase: samsung_kdp_init done\n");
#ifdef KSU_BISECT_SKIP_AFTER_KDP
    /* BISECTION round 3 (see HANDOFF.md): round 2 (SKIP_AFTER_DEFEX) STILL
     * crashed, narrowing to {resolver,blob,kdp_init,s21 caches,mount_ns,
     * prepare_creds,defex_init}. This splits further: resolver/blob/kdp_init
     * on one side, s21-caches/mount_ns/prepare_creds/defex_init on the other. */
    pr_info("ksu phase: KSU_BISECT_SKIP_AFTER_KDP set, returning before s21 caches\n");
    return 0;
#endif

#ifdef CONFIG_KSU_S21_54
    ksu_s21_hashtab_cache_init();
    ksu_s21_ebitmap_cache_init();
    ksu_s21_avtab_cache_init();
    ksu_mount_ns_54_init();
    pr_info("ksu phase: s21 caches+mountns done\n");
#endif

    pr_info("ksu phase: calling prepare_creds\n");
    ksu_cred = ksu_b_prepare_creds();
    pr_info("ksu phase: prepare_creds done\n");
    if (!ksu_cred) {
        pr_err("prepare cred failed!\n");
        ksu_samsung_kdp_exit();
        return -ENOSYS;
    }

    ret = ksu_samsung_defex_init();
    if (ret) {
        ksu_put_cred(ksu_cred);
        ksu_samsung_kdp_exit();
        return ret;
    }

#ifdef CONFIG_KSU_S21_54
    /* Fail before registering callbacks if the stock policy cannot be read
     * or updated. No partially initialized module may survive this error.
     */
    if (ksu_late_loaded) {
        ret = apply_kernelsu_rules();
        if (ret) {
            ksu_samsung_defex_exit();
            ksu_put_cred(ksu_cred);
            ksu_cred = NULL;
            ksu_samsung_kdp_exit();
            return ret;
        }
    }
#endif

    pr_info("ksu phase: defex+rules done\n");
#ifdef KSU_BISECT_SKIP_AFTER_DEFEX
    /* BISECTION round 2 (see HANDOFF.md): round 1 (KSU_BISECT_SKIP_LATE_INIT)
     * survived with the ENTIRE late-load branch skipped, proving the crash is
     * somewhere in the first ~18 calls before it. This narrows further:
     * everything up to and including ksu_samsung_defex_init() on one side,
     * ksu_syscall_hook_init()..ksu_mark() on the other. */
    pr_info("ksu phase: KSU_BISECT_SKIP_AFTER_DEFEX set, returning before syscall_hook_init\n");
    goto bisect_skip_late_init;
#endif
    ksu_syscall_hook_init();
    pr_info("ksu phase: syscall hooks done\n");

    ksu_feature_init();
    pr_info("ksu phase: feature_init done\n");
    ksu_sulog_init();
    pr_info("ksu phase: sulog_init done\n");
    ksu_adb_root_init();
    pr_info("ksu phase: adb_root_init done\n");
    ksu_lsm_hook_init();
    pr_info("ksu phase: lsm_hook_init done\n");
    ksu_su_bprm_init();
    pr_info("ksu phase: su_bprm_init done\n");
    ksu_selinux_hide_init();
    pr_info("ksu phase: selinux_hide_init done\n");

    ksu_supercalls_init();
    pr_info("ksu phase: init complete\n");
    ksu_mark("/dev/dfINIT");
    pr_info("ksu phase: marked dfINIT, ksu_late_loaded=%d\n", ksu_late_loaded);

#ifdef KSU_BISECT_SKIP_LATE_INIT
    /* BISECTION (source-rebuild bring-up, see HANDOFF.md): the device
     * hard-locks during insmod with the full late-load branch active, and
     * the exact crashing call hasn't been identified (no pstore, live dmesg
     * capture lost the tail to buffering). This short-circuits BEFORE
     * setup_ksu_cred..track_throne to test whether everything up to and
     * including "marked dfINIT" is safe on its own. Remove this gate (or
     * build without -DKSU_BISECT_SKIP_LATE_INIT) to re-enable the full path. */
    pr_info("ksu phase: KSU_BISECT_SKIP_LATE_INIT set, returning before late-load branch\n");
    goto bisect_skip_late_init;
#endif

    if (ksu_late_loaded) {
        pr_info("ksu phase: late-load branch entered\n");
        pr_info("late load mode, skipping kprobe hooks\n");

#ifndef CONFIG_KSU_S21_54
        apply_kernelsu_rules();
#endif
        /* HZC2: cache_sid() NULL-derefs in core string resolution against
         * the freshly-published policy (RCNT 164) — sidtab content issue,
         * not calling convention (bridge verified). All is_sid_match users
         * have string fallbacks; file labeling degrades (sid 0) until the
         * policy parser is fixed. Skip for now: basic su first. */
        // cache_sid();
        pr_info("ksu phase: calling setup_ksu_cred\n");
        setup_ksu_cred();
        pr_info("ksu phase: setup_ksu_cred done\n");

        // Grant current process (ksud late-load) root
        // with KSU SELinux domain before enforcing SELinux, so it
        // can continue to access /data/app etc. after enforcement.
        pr_info("ksu phase: calling escape_to_root_for_init\n");
        escape_to_root_for_init();
        pr_info("ksu phase: escape_to_root_for_init done\n");

        pr_info("ksu phase: calling ksu_allowlist_init\n");
        ksu_allowlist_init();
        pr_info("ksu phase: calling ksu_load_allow_list\n");
        ksu_load_allow_list();
        pr_info("ksu phase: calling ksu_umount_scan_modules\n");
        ksu_umount_scan_modules();
        pr_info("ksu phase: allowlist+umount_scan done\n");

        pr_info("ksu phase: calling ksu_syscall_hook_manager_init\n");
        ksu_syscall_hook_manager_init();
        pr_info("ksu phase: ksu_syscall_hook_manager_init done\n");

        pr_info("ksu phase: calling ksu_throne_tracker_init\n");
        ksu_throne_tracker_init();
        pr_info("ksu phase: calling ksu_observer_init\n");
        ksu_observer_init();
        pr_info("ksu phase: calling ksu_file_wrapper_init\n");
        ksu_file_wrapper_init();
        pr_info("ksu phase: throne_tracker+observer+file_wrapper done\n");

        ksu_boot_completed = true;
        pr_info("ksu phase: calling track_throne\n");
        track_throne(false);
        pr_info("ksu phase: track_throne done\n");

        /*
         * TEST-ONLY (source-rebuild bring-up, see HANDOFF.md): this device's
         * SELinux is DELIBERATELY kept Permissive for testing, with a known
         * partial-enforcement quirk already (service_manager denials under
         * global Permissive) and a documented, unfixed cache_sid() NULL-deref
         * tied to the freshly-published policy (see comment above). Forcing
         * full enforcement here fights that deliberate state and is a live
         * candidate for the init-time crash under investigation. Neutralized
         * (not deleted) pending root-causing the crash; restore once the
         * published policy's sidtab issue is actually fixed.
         */
        pr_info("ksu phase: SKIPPING setenforce(true) -- neutralized for bring-up, see HANDOFF.md\n");
        // if (!getenforce()) {
        //     pr_info("Permissive SELinux, enforcing\n");
        //     setenforce(true);
        // }

    } else {
        ksu_syscall_hook_manager_init();

        ksu_allowlist_init();

        ksu_throne_tracker_init();

        ksu_ksud_init();

        ksu_file_wrapper_init();
    }

#ifdef KSU_BISECT_SKIP_LATE_INIT
bisect_skip_late_init:
#endif
#ifdef MODULE
#ifndef CONFIG_KSU_DEBUG
    kobject_del(&THIS_MODULE->mkobj.kobj);
#endif
#endif
    return 0;
}

void __exit kernelsu_exit(void)
{
    // Phase 1: Stop all hooks first to prevent new callbacks
    ksu_syscall_hook_manager_exit();

    ksu_supercalls_exit();

    if (!ksu_late_loaded)
        ksu_ksud_exit();

    // Wait for any in-flight RCU readers (e.g. handler traversing allow_list)
    synchronize_rcu();

    // Phase 2: Now safe to release data structures
    ksu_observer_exit();

    ksu_throne_tracker_exit();

    ksu_allowlist_exit();

    ksu_selinux_hide_exit();
    ksu_lsm_hook_exit();
    ksu_adb_root_exit();
    ksu_sulog_exit();
    ksu_feature_exit();

    ksu_samsung_defex_exit();
    ksu_put_cred(ksu_cred);
    ksu_samsung_kdp_exit();
}

#if NEED_OWN_STACKPROTECTOR
module_init(kernelsu_init_early);
#else
module_init(kernelsu_init);
#endif
module_exit(kernelsu_exit);

MODULE_LICENSE("GPL");
MODULE_AUTHOR("weishu");
MODULE_DESCRIPTION("Android KernelSU");
#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 13, 0)
MODULE_IMPORT_NS("VFS_internal_I_am_really_a_filesystem_and_am_NOT_a_driver");
#else
/*
 * NOTE (checked against build/samsung-g998u-source, do not re-litigate):
 * fs/Makefile injects -DANDROID_GKI_VFS_EXPORT_ONLY=VFS_internal_I_am_really_a_filesystem_and_am_NOT_a_driver
 * as a build flag scoped to fs/*.c, so EXPORT_SYMBOL_NS(kern_path,
 * ANDROID_GKI_VFS_EXPORT_ONLY) in fs/namei.c (and kernel_read/kernel_write/
 * dentry_open likewise) expands to the SAME raw namespace token used below.
 * Confirmed via dmesg against a real insmod attempt: the kernel reports the
 * symbol's namespace as exactly "VFS_internal_I_am_really_a_filesystem_and_am_NOT_a_driver"
 * on this tree too, i.e. the unmodified line below was already correct.
 */
MODULE_IMPORT_NS(VFS_internal_I_am_really_a_filesystem_and_am_NOT_a_driver);
#endif
