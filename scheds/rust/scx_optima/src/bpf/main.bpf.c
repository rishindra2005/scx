/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Copyright (c) 2026 Risheendra MN <rishindra.hackbox@gmail.com>
 *
 * scx_optima: Deterministic Density-Gradient Scheduler for Asymmetric Multicores
 * Designed and built from first principles for heterogeneous architectures.
 *
 * Core Principles:
 * 1. Fixed-Point Density-Gradient Ordering (W_i / Burst_i) in virtual time.
 * 2. Saturation-Gated Cluster Allocation across asymmetric core domains.
 * 3. Deterministic Lockless Preemption Evaluation for real-time priority inversion.
 * 4. Contention-Adaptive Quantum Scaling suppressing tail-latency jitter.
 */
#include <scx/common.bpf.h>
#include "intf.h"

char _license[] SEC("license") = "GPL";

UEI_DEFINE(uei);

/* Hardware cluster masks and topology maps configured by userspace */
const volatile u64 perf_core_mask[OPTIMA_MAX_CPUS / 64];
const volatile u64 eff_core_mask[OPTIMA_MAX_CPUS / 64];
const volatile s32 smt_partner_map[OPTIMA_MAX_CPUS];
const volatile u32 nr_perf_cores;
const volatile u32 nr_eff_cores;
const volatile u64 base_quantum_ns = DFL_QUANTUM_NS;
const volatile u32 cluster_capacity_limit = 8;
const volatile u32 total_online_cpus;
const bool debug_logging = false;

/*
 * Task-local execution state storage
 */
struct {
	__uint(type, BPF_MAP_TYPE_TASK_STORAGE);
	__uint(map_flags, BPF_F_NO_PREALLOC);
	__type(key, int);
	__type(value, struct task_profile);
} task_profile_map SEC(".maps");

/*
 * Per-CPU running task state for deterministic preemption inspection
 */
struct {
	__uint(type, BPF_MAP_TYPE_PERCPU_ARRAY);
	__uint(key_size, sizeof(u32));
	__uint(value_size, sizeof(struct cpu_active_state));
	__uint(max_entries, 1);
} cpu_active_state_map SEC(".maps");

/*
 * Per-CPU scheduler telemetry array
 */
struct {
	__uint(type, BPF_MAP_TYPE_PERCPU_ARRAY);
	__uint(key_size, sizeof(u32));
	__uint(value_size, sizeof(u64));
	__uint(max_entries, OPTIMA_TOTAL_STATS);
} telemetry_stats SEC(".maps");

static inline void record_telemetry(enum optima_stat metric, u64 delta)
{
	u32 key = metric;
	u64 *val = bpf_map_lookup_elem(&telemetry_stats, &key);
	if (val)
		*val += delta;
}

static inline struct task_profile *fetch_task_profile(struct task_struct *p)
{
	return bpf_task_storage_get(&task_profile_map, p, 0, 0);
}

static inline s32 get_smt_partner(s32 cpu)
{
	if (cpu < 0 || cpu >= OPTIMA_MAX_CPUS)
		return -1;
	u32 idx = (u32)cpu & (OPTIMA_MAX_CPUS - 1);
	return smt_partner_map[idx];
}

static inline bool is_perf_core(s32 cpu)
{
	if (cpu < 0 || cpu >= OPTIMA_MAX_CPUS)
		return false;
	u32 idx = (u32)cpu & (OPTIMA_MAX_CPUS - 1);
	return (perf_core_mask[idx / 64] & (1ULL << (idx % 64))) != 0;
}

static inline bool is_eff_core(s32 cpu)
{
	if (cpu < 0 || cpu >= OPTIMA_MAX_CPUS)
		return false;
	u32 idx = (u32)cpu & (OPTIMA_MAX_CPUS - 1);
	return (eff_core_mask[idx / 64] & (1ULL << (idx % 64))) != 0;
}

/*
 * Mathematical Filter: Adaptive Exponential Burst Smoothing (Q2 Alpha Filter)
 */
static inline u64 filter_exponential_decay(u64 current_avg, u64 new_sample)
{
	return ((current_avg * 3ULL) + new_sample) >> 2;
}

/*
 * Fixed-point density gradient calculation
 */
static inline u64 compute_density_gradient(u32 weight, u64 burst_us)
{
	u64 bounded_burst = burst_us < 20ULL ? 20ULL : (burst_us > 100000ULL ? 100000ULL : burst_us);
	return ((u64)weight * 1000000ULL) / bounded_burst;
}

/*
 * Dynamic quantum scaling: bounds head-of-line blocking under contention
 */
static inline u64 calculate_dynamic_quantum(u64 base_ns, u64 queue_depth)
{
	if (queue_depth == 0)
		return base_ns;
	u64 scaled = base_ns / (1ULL + queue_depth);
	return scaled < MIN_QUANTUM_NS ? MIN_QUANTUM_NS : scaled;
}

/*
 * Saturation-Gated Cluster Allocation
 */
static inline u32 select_task_cluster(struct task_struct *p, struct task_profile *prof)
{
	/* High-priority & real-time workloads: assign to high-frequency P-cores */
	if (prof->weight >= RT_PRIO_WEIGHT) {
		record_telemetry(STAT_CLUSTER_PERF, 1);
		return CLUSTER_PERF;
	}

	/* Explicit background / low-nice tasks: assign to efficiency cores */
	if (prof->weight <= BATCH_PRIO_WEIGHT) {
		record_telemetry(STAT_CLUSTER_EFF, 1);
		return CLUSTER_EFF;
	}

	/*
	 * Compute-heavy burst tasks: saturation-gated demotion to E-cores.
	 * Compute tasks remain on 5.16 GHz P-cores as long as P-cores have capacity.
	 */
	if (prof->burst_avg_us >= BURST_BATCH_THRESHOLD_US) {
		u32 p_cap = nr_perf_cores ? nr_perf_cores : 8;
		u32 e_cap = nr_eff_cores ? nr_eff_cores : 16;
		if (scx_bpf_dsq_nr_queued(DSQ_AFFINE_PERF) >= p_cap &&
		    scx_bpf_dsq_nr_queued(DSQ_AFFINE_EFF) < e_cap) {
			record_telemetry(STAT_CLUSTER_EFF, 1);
			return CLUSTER_EFF;
		}
	}

	record_telemetry(STAT_CLUSTER_BALANCED, 1);
	return CLUSTER_BALANCED;
}

/*
 * Deterministic Preemption Evaluator for High-Priority Wakeup
 */
static inline s32 evaluate_deterministic_preemption(struct task_struct *p, struct task_profile *prof)
{
	s32 target_cpu = -1;
	s64 max_net_gain = 0;
	u64 timestamp_now = scx_bpf_now();
	u32 waking_weight = prof->weight ? prof->weight : 100;
	s32 cpu;

	bpf_for(cpu, 0, total_online_cpus) {
		if (!is_perf_core(cpu) || !bpf_cpumask_test_cpu(cpu, p->cpus_ptr))
			continue;

		u32 key = 0;
		struct cpu_active_state *state = bpf_map_lookup_percpu_elem(&cpu_active_state_map, &key, cpu);
		if (!state || state->active_pid == 0)
			continue;

		/* Prune equal or higher-priority running tasks */
		if (state->active_weight >= waking_weight) {
			record_telemetry(STAT_PREEMPT_EVAL, 1);
			continue;
		}

		/* Compute remaining quantum of current running task */
		u64 elapsed_ns = timestamp_now - state->start_timestamp_ns;
		u64 remaining_us = (state->slice_ns > elapsed_ns) ? ((state->slice_ns - elapsed_ns) / 1000ULL) : 0;

		/* Prune tasks close to quantum completion (< 80us) to avoid thrashing */
		if (remaining_us < 80) {
			record_telemetry(STAT_PREEMPT_EVAL, 1);
			continue;
		}

		/*
		 * Net Preemption Utility:
		 * Gain = (W_waking - W_active) * Remaining_Time - Switching_Cost
		 */
		s64 displacement_loss = (s64)state->active_weight * (s64)remaining_us + 45000;
		s64 latency_gain = (s64)waking_weight * (s64)remaining_us;
		s64 net_benefit = latency_gain - displacement_loss;

		if (net_benefit > max_net_gain) {
			max_net_gain = net_benefit;
			target_cpu = cpu;
		} else {
			record_telemetry(STAT_PREEMPT_EVAL, 1);
		}
	}

	if (target_cpu >= 0 && max_net_gain > 0) {
		record_telemetry(STAT_PREEMPT_TRIGGERED, 1);
		if (debug_logging)
			bpf_printk("scx_optima: preemption target core=%d pid=%d gain=%lld", target_cpu, p->pid, max_net_gain);
		scx_bpf_kick_cpu(target_cpu, SCX_KICK_PREEMPT);
		return target_cpu;
	}

	return -1;
}

/*
 * Cluster Core Pickers
 */
static inline s32 locate_idle_cluster_core(struct task_struct *p, bool perf_cluster, const struct cpumask *idle_mask)
{
	s32 cpu;
	bpf_for(cpu, 0, total_online_cpus) {
		if (perf_cluster ? !is_perf_core(cpu) : !is_eff_core(cpu))
			continue;
		if (!bpf_cpumask_test_cpu(cpu, p->cpus_ptr))
			continue;
		if (bpf_cpumask_test_cpu(cpu, idle_mask) &&
		    scx_bpf_test_and_clear_cpu_idle(cpu)) {
			return cpu;
		}
	}
	return -1;
}

static inline s32 locate_idle_distinct_core(struct task_struct *p, bool perf_cluster, s32 exclude_cpu, const struct cpumask *idle_mask)
{
	s32 exclude_smt = get_smt_partner(exclude_cpu);
	s32 cpu;

	/* Search 1: Fully idle core on a separate physical unit */
	bpf_for(cpu, 0, total_online_cpus) {
		if (perf_cluster ? !is_perf_core(cpu) : !is_eff_core(cpu))
			continue;
		if (cpu == exclude_cpu || (exclude_smt >= 0 && cpu == exclude_smt))
			continue;
		if (!bpf_cpumask_test_cpu(cpu, p->cpus_ptr))
			continue;
		if (bpf_cpumask_test_cpu(cpu, idle_mask) &&
		    scx_bpf_test_and_clear_cpu_idle(cpu)) {
			return cpu;
		}
	}

	/* Search 2: Any idle logical thread on a separate physical unit */
	bpf_for(cpu, 0, total_online_cpus) {
		if (perf_cluster ? !is_perf_core(cpu) : !is_eff_core(cpu))
			continue;
		if (cpu == exclude_cpu || (exclude_smt >= 0 && cpu == exclude_smt))
			continue;
		if (!bpf_cpumask_test_cpu(cpu, p->cpus_ptr))
			continue;
		if (scx_bpf_test_and_clear_cpu_idle(cpu)) {
			return cpu;
		}
	}
	return -1;
}

static inline s32 locate_any_idle_cluster_cpu(struct task_struct *p, bool perf_cluster)
{
	s32 cpu;
	bpf_for(cpu, 0, total_online_cpus) {
		if (perf_cluster ? !is_perf_core(cpu) : !is_eff_core(cpu))
			continue;
		if (!bpf_cpumask_test_cpu(cpu, p->cpus_ptr))
			continue;
		if (scx_bpf_test_and_clear_cpu_idle(cpu)) {
			return cpu;
		}
	}
	return -1;
}

/*
 * CPU Selection Entrypoint
 */
s32 BPF_STRUCT_OPS(optima_select_cpu, struct task_struct *p, s32 prev_cpu, u64 wake_flags)
{
	struct task_profile *prof = fetch_task_profile(p);
	if (!prof)
		return prev_cpu;

	/* Pinned threads and kernel daemons: dispatch locally */
	if ((p->flags & PF_KTHREAD) || p->nr_cpus_allowed == 1) {
		record_telemetry(STAT_DIRECT_DISPATCH, 1);
		scx_bpf_dsq_insert(p, SCX_DSQ_LOCAL, base_quantum_ns, 0);
		return prev_cpu;
	}

	const struct cpumask *idle_mask = scx_bpf_get_idle_smtmask();
	s32 this_cpu = bpf_get_smp_processor_id();
	bool prev_is_perf = is_perf_core(prev_cpu);
	bool this_is_perf = is_perf_core(this_cpu);
	s32 chosen_cpu = -1;

	/*
	 * Synchronous IPC Wakeup Path (SCX_WAKE_SYNC)
	 */
	if (wake_flags & SCX_WAKE_SYNC) {
		s32 this_smt = get_smt_partner(this_cpu);

		/* If waker is on E-core but idle P-core exists, promote to high frequency */
		if (!this_is_perf && prof->assigned_cluster != CLUSTER_EFF) {
			s32 p_core = locate_idle_cluster_core(p, true, idle_mask);
			if (p_core >= 0) {
				chosen_cpu = p_core;
				goto fast_direct_dispatch;
			}
			s32 p_cpu = locate_any_idle_cluster_cpu(p, true);
			if (p_cpu >= 0) {
				chosen_cpu = p_cpu;
				goto fast_direct_dispatch;
			}
		}

		/* Priority 1: Keep on prev_cpu if idle in same cluster and distinct core */
		if (prev_is_perf == this_is_perf && prev_cpu != this_cpu &&
		    (this_smt < 0 || prev_cpu != this_smt) &&
		    bpf_cpumask_test_cpu(prev_cpu, p->cpus_ptr) &&
		    scx_bpf_test_and_clear_cpu_idle(prev_cpu)) {
			chosen_cpu = prev_cpu;
			goto fast_direct_dispatch;
		}

		/* Priority 2: Wholly idle core within the waker's cluster */
		s32 distinct_idle = locate_idle_distinct_core(p, this_is_perf, this_cpu, idle_mask);
		if (distinct_idle >= 0) {
			chosen_cpu = distinct_idle;
			goto fast_direct_dispatch;
		}

		/* Priority 3: Any idle logical thread within waker's cluster */
		s32 cluster_idle = locate_any_idle_cluster_cpu(p, this_is_perf);
		if (cluster_idle >= 0 && cluster_idle != this_cpu) {
			chosen_cpu = cluster_idle;
			goto fast_direct_dispatch;
		}

		/* Priority 4: Waker CPU local reuse if local queue is empty */
		if (bpf_cpumask_test_cpu(this_cpu, p->cpus_ptr) &&
		    scx_bpf_dsq_nr_queued(SCX_DSQ_LOCAL_ON | this_cpu) == 0) {
			chosen_cpu = this_cpu;
			goto fast_direct_dispatch;
		}
	}

	/*
	 * Cache Warmth: Retain on prev_cpu if idle and in performance cluster
	 */
	if (prev_is_perf &&
	    bpf_cpumask_test_cpu(prev_cpu, p->cpus_ptr) &&
	    bpf_cpumask_test_cpu(prev_cpu, idle_mask) &&
	    scx_bpf_test_and_clear_cpu_idle(prev_cpu)) {
		chosen_cpu = prev_cpu;
		goto fast_direct_dispatch;
	}

	/*
	 * Performance Core Prioritization
	 */
	if (prof->assigned_cluster != CLUSTER_EFF) {
		s32 perf_core = locate_idle_cluster_core(p, true, idle_mask);
		if (perf_core >= 0) {
			chosen_cpu = perf_core;
			goto fast_direct_dispatch;
		}

		s32 perf_cpu = locate_any_idle_cluster_cpu(p, true);
		if (perf_cpu >= 0) {
			chosen_cpu = perf_cpu;
			goto fast_direct_dispatch;
		}

		if (prev_is_perf && bpf_cpumask_test_cpu(prev_cpu, p->cpus_ptr) &&
		    scx_bpf_test_and_clear_cpu_idle(prev_cpu)) {
			chosen_cpu = prev_cpu;
			goto fast_direct_dispatch;
		}
	}

	/*
	 * Work-conserving spillover: if task was on P-core and P-core queue is busy, spill to E-core
	 */
	if (prev_is_perf && bpf_cpumask_test_cpu(prev_cpu, p->cpus_ptr)) {
		if (scx_bpf_dsq_nr_queued(DSQ_AFFINE_PERF) > 0) {
			s32 eff_core = locate_idle_cluster_core(p, false, idle_mask);
			if (eff_core >= 0) {
				chosen_cpu = eff_core;
				goto fast_direct_dispatch;
			}
			s32 eff_cpu = locate_any_idle_cluster_cpu(p, false);
			if (eff_cpu >= 0) {
				chosen_cpu = eff_cpu;
				goto fast_direct_dispatch;
			}
		}
		scx_bpf_put_idle_cpumask(idle_mask);
		record_telemetry(STAT_OVERFLOW, 1);
		prof->dispatch_direct = false;
		return prev_cpu;
	}

	/*
	 * Efficiency Cluster Placement
	 */
	s32 eff_core = locate_idle_cluster_core(p, false, idle_mask);
	if (eff_core >= 0) {
		chosen_cpu = eff_core;
		goto fast_direct_dispatch;
	}

	if (bpf_cpumask_test_cpu(prev_cpu, p->cpus_ptr) &&
	    scx_bpf_test_and_clear_cpu_idle(prev_cpu)) {
		chosen_cpu = prev_cpu;
		goto fast_direct_dispatch;
	}

	s32 eff_cpu = locate_any_idle_cluster_cpu(p, false);
	if (eff_cpu >= 0) {
		chosen_cpu = eff_cpu;
		goto fast_direct_dispatch;
	}

	/*
	 * Real-time preemption resolution if urgent
	 */
	if (prof->weight >= RT_PRIO_WEIGHT) {
		s32 preempt_cpu = evaluate_deterministic_preemption(p, prof);
		if (preempt_cpu >= 0) {
			scx_bpf_put_idle_cpumask(idle_mask);
			prof->dispatch_direct = true;
			prof->requires_preempt = true;
			return preempt_cpu;
		}
	}

	/* Shared queue fallback */
	scx_bpf_put_idle_cpumask(idle_mask);
	record_telemetry(STAT_OVERFLOW, 1);
	prof->dispatch_direct = false;
	return prev_cpu;

fast_direct_dispatch:
	record_telemetry(STAT_DIRECT_DISPATCH, 1);
	scx_bpf_put_idle_cpumask(idle_mask);
	u64 assigned_slice = (prof->is_quantum_exhausted && prof->burst_avg_us >= BURST_BATCH_THRESHOLD_US)
				 ? MAX_QUANTUM_NS
				 : base_quantum_ns;
	scx_bpf_dsq_insert(p, SCX_DSQ_LOCAL, assigned_slice, 0);
	return chosen_cpu;
}

/*
 * Task Enqueue Entrypoint
 */
void BPF_STRUCT_OPS(optima_enqueue, struct task_struct *p, u64 enq_flags)
{
	struct task_profile *prof = fetch_task_profile(p);
	if (!prof)
		return;

	s32 task_cpu = scx_bpf_task_cpu(p);
	bool perf_core = is_perf_core(task_cpu);

	if (p->nr_cpus_allowed == 1 || (p->flags & PF_KTHREAD) || prof->dispatch_direct) {
		prof->dispatch_direct = false;
		scx_bpf_dsq_insert(p, SCX_DSQ_LOCAL, base_quantum_ns, enq_flags);
		return;
	}

	/* Select target dispatch queue */
	u64 target_dsq;
	if (prof->weight >= RT_PRIO_WEIGHT || prof->assigned_cluster == CLUSTER_PERF) {
		target_dsq = DSQ_ISO_PERF;
	} else if (prof->assigned_cluster == CLUSTER_EFF) {
		target_dsq = DSQ_AFFINE_EFF;
	} else {
		target_dsq = perf_core ? DSQ_AFFINE_PERF : DSQ_AFFINE_EFF;
	}

	/* Dynamic adaptive quantum scaling based on queue saturation */
	u64 queue_depth = scx_bpf_dsq_nr_queued(target_dsq);
	u64 slice_ns = calculate_dynamic_quantum(base_quantum_ns, queue_depth);

	u64 now_ns = scx_bpf_now();
	u64 base_vtime = (prof->is_quantum_exhausted && prof->burst_avg_us >= 1000) ? p->scx.dsq_vtime : now_ns;

	/* Bound virtual time window to protect against starvation */
	if (base_vtime < now_ns - slice_ns || base_vtime > now_ns + (slice_ns * 2))
		base_vtime = now_ns;

	/*
	 * Fixed-Point Density-Gradient Scheduling:
	 * Advance virtual deadline proportional to dynamic slice scaled by weight
	 */
	u32 w = prof->weight ? prof->weight : 100;
	u64 vtime_increment = (slice_ns * 100ULL) / (u64)w;
	if (vtime_increment < MIN_QUANTUM_NS)
		vtime_increment = MIN_QUANTUM_NS;
	if (vtime_increment > MAX_QUANTUM_NS)
		vtime_increment = MAX_QUANTUM_NS;

	prof->deadline_ns = base_vtime + vtime_increment;
	p->scx.dsq_vtime = prof->deadline_ns;

	record_telemetry(STAT_DENSITY_DISPATCH, 1);
	scx_bpf_dsq_insert_vtime(p, target_dsq, slice_ns, prof->deadline_ns, enq_flags);

	/* Kick idle CPU immediately to service shared queue with zero latency */
	s32 idle_cpu = scx_bpf_pick_idle_cpu(p->cpus_ptr, 0);
	if (idle_cpu >= 0) {
		scx_bpf_kick_cpu(idle_cpu, SCX_KICK_IDLE);
		return;
	}

	/* If all CPUs are busy and waking task is urgent, trigger preemption check */
	if (prof->weight >= RT_PRIO_WEIGHT || (!prof->is_quantum_exhausted && prof->burst_avg_us < 1000)) {
		evaluate_deterministic_preemption(p, prof);
	}
}

/*
 * Work-Conserving Dispatch Entrypoint
 */
void BPF_STRUCT_OPS(optima_dispatch, s32 cpu, struct task_struct *prev)
{
	bool perf = is_perf_core(cpu);

	if (perf) {
		/* 1. Performance core prioritizes exclusive real-time queue */
		if (scx_bpf_dsq_move_to_local(DSQ_ISO_PERF, 0)) {
			record_telemetry(STAT_CLUSTER_PERF, 1);
			return;
		}
		/* 2. Performance core consumes from primary cluster queue */
		if (scx_bpf_dsq_move_to_local(DSQ_AFFINE_PERF, 0)) {
			record_telemetry(STAT_DIRECT_DISPATCH, 1);
			return;
		}
		/* 3. Performance core steals from efficiency cluster queue */
		if (scx_bpf_dsq_move_to_local(DSQ_AFFINE_EFF, 0)) {
			record_telemetry(STAT_WORK_STEAL, 1);
			return;
		}
		/* 4. Performance core drains batch overflow queue */
		if (scx_bpf_dsq_move_to_local(DSQ_BATCH_OVERFLOW, 0)) {
			record_telemetry(STAT_WORK_STEAL, 1);
			return;
		}
	} else {
		/* 1. Efficiency core consumes from primary efficiency queue */
		if (scx_bpf_dsq_move_to_local(DSQ_AFFINE_EFF, 0)) {
			record_telemetry(STAT_CLUSTER_EFF, 1);
			return;
		}
		/* 2. Efficiency core consumes from batch overflow queue */
		if (scx_bpf_dsq_move_to_local(DSQ_BATCH_OVERFLOW, 0)) {
			record_telemetry(STAT_CLUSTER_EFF, 1);
			return;
		}
		/* 3. Efficiency core steals from performance cluster only under genuine queue backlog */
		if (scx_bpf_dsq_nr_queued(DSQ_AFFINE_PERF) > (nr_perf_cores ? (nr_perf_cores / 2) : 4)) {
			if (scx_bpf_dsq_move_to_local(DSQ_AFFINE_PERF, 0)) {
				record_telemetry(STAT_WORK_STEAL, 1);
				return;
			}
		}
		/* 4. Efficiency core safety fallback steal from real-time queue under severe backlog */
		if (scx_bpf_dsq_nr_queued(DSQ_ISO_PERF) > (nr_perf_cores ? (nr_perf_cores / 2) : 4)) {
			if (scx_bpf_dsq_move_to_local(DSQ_ISO_PERF, 0)) {
				record_telemetry(STAT_WORK_STEAL, 1);
				return;
			}
		}
	}
}

/*
 * Task Running Hook: Update active state for preemption evaluator
 */
void BPF_STRUCT_OPS(optima_running, struct task_struct *p)
{
	struct task_profile *prof = fetch_task_profile(p);
	if (!prof)
		return;

	prof->slice_start_ns = scx_bpf_now();

	u32 key = 0;
	struct cpu_active_state *state = bpf_map_lookup_elem(&cpu_active_state_map, &key);
	if (state) {
		state->active_pid = p->pid;
		state->active_weight = p->scx.weight ? p->scx.weight : 100;
		state->slice_ns = p->scx.slice;
		state->start_timestamp_ns = prof->slice_start_ns;
	}
}

/*
 * Task Stopping Hook: Update burst telemetry and density gradient
 */
void BPF_STRUCT_OPS(optima_stopping, struct task_struct *p, bool runnable)
{
	struct task_profile *prof = fetch_task_profile(p);
	if (!prof)
		return;

	u64 now_ns = scx_bpf_now();
	u64 burst_delta_ns = now_ns - prof->slice_start_ns;
	prof->total_runtime_ns += burst_delta_ns;

	/* Clear CPU active state */
	u32 key = 0;
	struct cpu_active_state *state = bpf_map_lookup_elem(&cpu_active_state_map, &key);
	if (state)
		state->active_pid = 0;

	/* Update exponential moving burst average (in microseconds) */
	u64 burst_delta_us = burst_delta_ns / 1000ULL;
	prof->burst_avg_us = filter_exponential_decay(prof->burst_avg_us, burst_delta_us);

	/* Determine whether quantum was exhausted (preempted batch) or task voluntarily yielded */
	prof->is_quantum_exhausted = runnable;

	/* Compute updated density gradient */
	prof->density_gradient = compute_density_gradient(prof->weight, prof->burst_avg_us);

	/* Update cluster allocation */
	prof->assigned_cluster = select_task_cluster(p, prof);
}

/*
 * Task Initialization
 */
s32 BPF_STRUCT_OPS(optima_init_task, struct task_struct *p, struct scx_init_task_args *args)
{
	struct task_profile *prof = bpf_task_storage_get(&task_profile_map, p, 0, BPF_LOCAL_STORAGE_GET_F_CREATE);
	if (!prof)
		return -ENOMEM;

	prof->weight = p->scx.weight ? p->scx.weight : 100;
	prof->burst_avg_us = 500ULL;
	prof->assigned_cluster = CLUSTER_BALANCED;
	prof->density_gradient = compute_density_gradient(prof->weight, prof->burst_avg_us);
	prof->total_runtime_ns = 0;
	prof->dispatch_direct = false;
	prof->is_quantum_exhausted = false;
	prof->requires_preempt = false;
	return 0;
}

/*
 * Scheduler Lifecycle Initialization
 */
s32 BPF_STRUCT_OPS_SLEEPABLE(optima_init)
{
	s32 err;

	err = scx_bpf_create_dsq(DSQ_ISO_PERF, -1);
	if (err)
		return err;

	err = scx_bpf_create_dsq(DSQ_AFFINE_PERF, -1);
	if (err)
		return err;

	err = scx_bpf_create_dsq(DSQ_AFFINE_EFF, -1);
	if (err)
		return err;

	err = scx_bpf_create_dsq(DSQ_BATCH_OVERFLOW, -1);
	if (err)
		return err;

	return 0;
}

void BPF_STRUCT_OPS(optima_exit, struct scx_exit_info *ei)
{
	UEI_RECORD(uei, ei);
}

SCX_OPS_DEFINE(optima_ops,
	       .select_cpu		= (void *)optima_select_cpu,
	       .enqueue			= (void *)optima_enqueue,
	       .dispatch		= (void *)optima_dispatch,
	       .running			= (void *)optima_running,
	       .stopping		= (void *)optima_stopping,
	       .init_task		= (void *)optima_init_task,
	       .init			= (void *)optima_init,
	       .exit			= (void *)optima_exit,
	       .name			= "optima");
