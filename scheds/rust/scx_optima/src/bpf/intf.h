/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Copyright (c) 2026 Risheendra MN <rishindra.hackbox@gmail.com>
 *
 * scx_optima: Shared interface definitions between eBPF and userspace
 * Clean-room architecture for asymmetric multicore scheduling.
 */
#ifndef __SCX_OPTIMA_INTF_H
#define __SCX_OPTIMA_INTF_H

#include <stdbool.h>

#ifndef __KERNEL__
typedef unsigned char u8;
typedef unsigned short u16;
typedef unsigned int u32;
typedef unsigned long long u64;
typedef signed char s8;
typedef signed short s16;
typedef int s32;
typedef long long s64;
#endif

enum optima_constants {
	OPTIMA_MAX_CPUS			= 512,

	/* Hardware Cluster Identifiers */
	CLUSTER_PERF			= 0,	/* High-frequency primary cores (e.g. Zen 5 P-cores) */
	CLUSTER_BALANCED		= 1,	/* Interleaved / shared workload cluster */
	CLUSTER_EFF			= 2,	/* High-density efficiency cores (e.g. Zen 5c E-cores) */

	/* Lockless Dispatch Queue Identifiers */
	DSQ_ISO_PERF			= 100,	/* Isolated real-time / deadline-critical tasks */
	DSQ_AFFINE_PERF			= 101,	/* High-frequency P-core cluster shared queue */
	DSQ_AFFINE_EFF			= 102,	/* High-efficiency E-core cluster shared queue */
	DSQ_BATCH_OVERFLOW		= 103,	/* Work-conserving background compute spillover */

	/* Execution Quantum Boundaries */
	MIN_QUANTUM_NS			= 500000ULL,	/* 500us minimum quantum under heavy concurrency */
	DFL_QUANTUM_NS			= 3000000ULL,	/* 3ms standard interactive base quantum */
	MAX_QUANTUM_NS			= 8000000ULL,	/* 8ms maximum quantum for isolated batch compute */

	/* Priority Thresholds */
	RT_PRIO_WEIGHT			= 500,		/* High-urgency interactive & real-time boundary */
	BATCH_PRIO_WEIGHT		= 50,		/* Deep background low-priority boundary */
	BURST_BATCH_THRESHOLD_US	= 3000,		/* 3ms burst runtime threshold for batch classification */
};

/*
 * Per-task execution profile stored in task-local kernel memory
 */
struct task_profile {
	u32 weight;			/* Task weight W_i derived from kernel nice level */
	u32 assigned_cluster;		/* Target hardware cluster (CLUSTER_PERF, CLUSTER_BALANCED, CLUSTER_EFF) */
	u64 burst_avg_us;		/* Filtered execution burst duration (microseconds) */
	u64 density_gradient;		/* Fixed-point density gradient (W_i << 16) / burst_avg_us */
	u64 deadline_ns;		/* Virtual-time deadline for deterministic priority ordering */
	u64 slice_start_ns;		/* Timestamp when current execution burst began */
	u64 total_runtime_ns;		/* Total cumulative execution duration */
	bool dispatch_direct;		/* Direct CPU queue injection flag */
	bool is_quantum_exhausted;	/* True if previous burst was interrupted by preemption */
	bool requires_preempt;		/* Urgent preemption flag for target core */
};

/*
 * Per-CPU execution tracker for lockless preemption evaluation
 */
struct cpu_active_state {
	u32 active_pid;			/* Currently scheduled task PID */
	u32 active_weight;		/* Currently running task weight */
	u64 slice_ns;			/* Assigned scheduling quantum */
	u64 start_timestamp_ns;		/* Quantum start timestamp in kernel monotonic time */
};

/*
 * Comprehensive scheduler telemetry counters
 */
enum optima_stat {
	STAT_DENSITY_DISPATCH,		/* Tasks ordered and dispatched via density gradient */
	STAT_CLUSTER_PERF,		/* Tasks routed to high-frequency performance cluster */
	STAT_CLUSTER_BALANCED,		/* Tasks assigned to balanced cluster */
	STAT_CLUSTER_EFF,		/* Tasks routed to efficiency compute cluster */
	STAT_PREEMPT_EVAL,		/* Candidate preemption branches evaluated */
	STAT_PREEMPT_TRIGGERED,		/* Deterministic preemption signals issued */
	STAT_DIRECT_DISPATCH,		/* Ultra-fast path direct local CPU injections */
	STAT_WORK_STEAL,		/* Work-conserving cross-cluster stolen tasks */
	STAT_OVERFLOW,			/* Saturated queue overflow dispatches */
	OPTIMA_TOTAL_STATS,
};

#endif /* __SCX_OPTIMA_INTF_H */
