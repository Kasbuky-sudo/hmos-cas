/* SPDX-License-Identifier: GPL-2.0 */
/*
 * cas: Android scheduler vendor hooks needed by the HarmonyOS AccessToken
 * module (components/access-token). The upstream 4.19 sm8250 tree ships only
 * memory.h and syscall_check.h, so the two task-lifetime hooks that ace5_tokens.c
 * registers were absent and the module failed to load with -ENOENT.
 */
#undef TRACE_SYSTEM
#define TRACE_SYSTEM android_vh_sched

#define TRACE_INCLUDE_PATH trace/hooks
#define TRACE_INCLUDE_FILE sched
#if !defined(_TRACE_HOOK_SCHED_H) || defined(TRACE_HEADER_MULTI_READ)
#define _TRACE_HOOK_SCHED_H
#include <linux/tracepoint.h>
#include <trace/hooks/vendor_hooks.h>

struct task_struct;

DECLARE_HOOK(android_vh_dup_task_struct,
	TP_PROTO(struct task_struct *child, struct task_struct *orig),
	TP_ARGS(child, orig));

DECLARE_HOOK(android_vh_free_task,
	TP_PROTO(struct task_struct *task),
	TP_ARGS(task));

#endif /* _TRACE_HOOK_SCHED_H */
/* This part must be outside protection */
#include <trace/define_trace.h>
