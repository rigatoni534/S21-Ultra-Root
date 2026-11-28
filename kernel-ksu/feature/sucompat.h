#ifndef __KSU_H_SUCOMPAT
#define __KSU_H_SUCOMPAT
#include <asm/ptrace.h>
#include <linux/types.h>

extern bool ksu_su_compat_enabled;

void ksu_sucompat_init(void);
void ksu_su_bprm_init(void);
void ksu_sucompat_exit(void);

// Handler functions exported for hook_manager
long ksu_handle_faccessat_sucompat(int orig_nr, struct pt_regs *regs);
long ksu_handle_stat_sucompat(int orig_nr, struct pt_regs *regs);
long ksu_handle_execve_sucompat(const char __user **filename_user, int orig_nr, struct pt_regs *regs);
void ksu_su_grant_on_exec(struct pt_regs *regs, long id);

// Queue async root grant for current (task_work, sleepable)
int ksu_su_grant_current_async(void);

// Queue the real grant task_work after a short hrtimer delay (lets the
// exec that detected su fully settle first -- see ksu_su_grant_on_exec).
void ksu_su_grant_schedule_deferred(void);

#endif