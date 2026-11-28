#ifndef __KSU_H_APP_PROFILE
#define __KSU_H_APP_PROFILE

#include "uapi/app_profile.h"

#define TIF_KSU_DISABLE_ESCAPE_WITH_ROOT 63
/* Deferred su-grant marker (see sucompat.c:ksu_su_grant_on_exec). Queuing
 * task_work (and the KDP cred-commit it runs) during the SAME execve's own
 * exit-to-userspace transition panics on this kernel (confirmed by
 * bisection: identical task_work_add + plain commit_creds() both crash
 * only when run from THIS exact timing window, not otherwise). Instead of
 * queuing immediately at exec-detection time, set this bit and queue the
 * real task_work on the task's NEXT syscall entry (sys_enter fires for
 * every syscall, same thread_info-flag technique already proven safe by
 * TIF_SYSCALL_TRACEPOINT/TIF_KSU_DISABLE_ESCAPE_WITH_ROOT above) -- by
 * then the exec's own transition has fully completed. */
#define TIF_KSU_PENDING_SU_GRANT 62

// Escalate current process to root with the appropriate profile
int escape_with_root_profile(void);

void escape_to_root_for_init(void);

#endif
