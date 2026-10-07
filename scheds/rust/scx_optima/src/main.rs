// SPDX-License-Identifier: GPL-2.0
//
// Copyright (c) 2026 Risheendra MN <rishindra.hackbox@gmail.com>
//
// scx_optima: Userspace Controller and Hardware Topology Engine
// Designed and implemented from first principles.

mod bpf_skel;
pub use bpf_skel::*;
pub mod bpf_intf;
pub use bpf_intf::*;
mod stats;
pub use stats::*;

use std::fs;
use std::mem::MaybeUninit;
use std::path::Path;
use std::sync::Arc;
use std::sync::atomic::{AtomicBool, Ordering};
use std::thread;
use std::time::Duration;

use anyhow::{Context, Result};
use clap::Parser;
use libbpf_rs::MapCore;
use log::info;
use scx_utils::{
    NR_CPU_IDS, build_id, compat, scx_ops_attach, scx_ops_load, scx_ops_open,
    try_set_rlimit_infinity, uei_exited, uei_report,
};

pub const SCHEDULER_NAME: &str = "scx_optima";

#[derive(Debug, Parser)]
#[clap(
    name = "scx_optima",
    about = "Adaptive Asymmetric Multicore Linux CPU Scheduler (Density-Gradient Dispatching)"
)]
struct CommandLineArgs {
    /// Base scheduling quantum in microseconds (sub-millisecond turnaround).
    #[clap(short = 's', long, default_value = "3000")]
    slice_us: u64,

    /// Live telemetry update interval in seconds (0 = disabled for maximum kernel throughput).
    #[clap(long, default_value = "0")]
    stats: u64,

    /// Verbose logging level.
    #[clap(short = 'v', long, action = clap::ArgAction::Count)]
    verbose: u8,
}

/// Discovers asymmetric CPU topology by inspecting hardware sysfs frequency attributes.
fn scan_processor_topology() -> (Vec<usize>, Vec<usize>, [u64; 8], [u64; 8]) {
    let cpu_count = *NR_CPU_IDS;
    let mut perf_cores = Vec::new();
    let mut eff_cores = Vec::new();
    let mut recorded_frequencies = Vec::with_capacity(cpu_count);

    let mut highest_observed_freq = 0u64;
    for cpu_id in 0..cpu_count {
        let freq_file = format!(
            "/sys/devices/system/cpu/cpu{}/cpufreq/cpuinfo_max_freq",
            cpu_id
        );
        let max_freq = fs::read_to_string(Path::new(&freq_file))
            .ok()
            .and_then(|val| val.trim().parse::<u64>().ok())
            .unwrap_or(0);
        recorded_frequencies.push(max_freq);
        if max_freq > highest_observed_freq {
            highest_observed_freq = max_freq;
        }
    }

    let mut perf_bitmask = [0u64; 8];
    let mut eff_bitmask = [0u64; 8];

    let frequency_cutoff = (highest_observed_freq as f64 * 0.85) as u64;
    for (cpu_id, &frequency) in recorded_frequencies.iter().enumerate() {
        if frequency >= frequency_cutoff && highest_observed_freq > 0 {
            perf_cores.push(cpu_id);
            perf_bitmask[cpu_id / 64] |= 1u64 << (cpu_id % 64);
        } else {
            eff_cores.push(cpu_id);
            eff_bitmask[cpu_id / 64] |= 1u64 << (cpu_id % 64);
        }
    }

    /* Fallback partitioning for homogeneous test environments */
    if eff_cores.is_empty() {
        perf_cores.clear();
        eff_cores.clear();
        perf_bitmask = [0u64; 8];
        eff_bitmask = [0u64; 8];
        for cpu_id in 0..cpu_count {
            if cpu_id < cpu_count / 2 {
                perf_cores.push(cpu_id);
                perf_bitmask[cpu_id / 64] |= 1u64 << (cpu_id % 64);
            } else {
                eff_cores.push(cpu_id);
                eff_bitmask[cpu_id / 64] |= 1u64 << (cpu_id % 64);
            }
        }
    }

    (perf_cores, eff_cores, perf_bitmask, eff_bitmask)
}

fn aggregate_telemetry(skel: &BpfSkel) -> Result<OptimaTelemetry> {
    let map = &skel.maps.telemetry_stats;
    let mut snapshot = OptimaTelemetry::default();
    let cpu_limit = libbpf_rs::num_possible_cpus()?;

    for metric_index in 0..bpf_intf::optima_stat_OPTIMA_TOTAL_STATS {
        let lookup_key = metric_index.to_ne_bytes();
        if let Ok(Some(percpu_buffer)) = map.lookup_percpu(&lookup_key, libbpf_rs::MapFlags::ANY) {
            let mut accumulated_value = 0u64;
            for cpu_slice in percpu_buffer.iter().take(cpu_limit) {
                if cpu_slice.len() >= 8 {
                    let mut raw_bytes = [0u8; 8];
                    raw_bytes.copy_from_slice(&cpu_slice[0..8]);
                    accumulated_value += u64::from_ne_bytes(raw_bytes);
                }
            }
            match metric_index {
                bpf_intf::optima_stat_STAT_DENSITY_DISPATCH => {
                    snapshot.density_dispatches = accumulated_value
                }
                bpf_intf::optima_stat_STAT_CLUSTER_PERF => {
                    snapshot.cluster_perf = accumulated_value
                }
                bpf_intf::optima_stat_STAT_CLUSTER_BALANCED => {
                    snapshot.cluster_balanced = accumulated_value
                }
                bpf_intf::optima_stat_STAT_CLUSTER_EFF => snapshot.cluster_eff = accumulated_value,
                bpf_intf::optima_stat_STAT_PREEMPT_EVAL => {
                    snapshot.preempt_eval = accumulated_value
                }
                bpf_intf::optima_stat_STAT_PREEMPT_TRIGGERED => {
                    snapshot.preempt_triggered = accumulated_value
                }
                bpf_intf::optima_stat_STAT_DIRECT_DISPATCH => {
                    snapshot.direct_dispatch = accumulated_value
                }
                bpf_intf::optima_stat_STAT_WORK_STEAL => snapshot.work_steal = accumulated_value,
                bpf_intf::optima_stat_STAT_OVERFLOW => snapshot.overflow = accumulated_value,
                _ => {}
            }
        }
    }

    Ok(snapshot)
}

fn main() -> Result<()> {
    let args = CommandLineArgs::parse();

    let mut log_config = simplelog::ConfigBuilder::new();
    log_config
        .set_time_offset_to_local()
        .expect("Failed to initialize local logger offset")
        .set_time_level(simplelog::LevelFilter::Error)
        .set_location_level(simplelog::LevelFilter::Off)
        .set_target_level(simplelog::LevelFilter::Off)
        .set_thread_level(simplelog::LevelFilter::Off);

    simplelog::TermLogger::init(
        simplelog::LevelFilter::Info,
        log_config.build(),
        simplelog::TerminalMode::Stderr,
        simplelog::ColorChoice::Auto,
    )?;

    info!(
        "{} v{} (Adaptive Asymmetric Multicore Scheduler)",
        SCHEDULER_NAME,
        build_id::full_version(env!("CARGO_PKG_VERSION"))
    );

    try_set_rlimit_infinity();

    let (perf_cores, eff_cores, perf_mask, eff_mask) = scan_processor_topology();
    info!("Hardware Topology Detected across {} CPUs:", *NR_CPU_IDS);
    info!("  -> High-Frequency Performance Cluster: {:?}", perf_cores);
    info!("  -> High-Density Efficiency Cluster:   {:?}", eff_cores);

    let mut skel_builder = BpfSkelBuilder::default();
    skel_builder.obj_builder.debug(args.verbose > 2);

    let mut open_obj = MaybeUninit::uninit();
    let mut skel = scx_ops_open!(skel_builder, &mut open_obj, optima_ops, Default::default())?;

    /* Map SMT thread sibling topology */
    let mut smt_siblings = [-1i32; 512];
    for (cpu_id, sibling_slot) in smt_siblings.iter_mut().enumerate().take(*NR_CPU_IDS) {
        let topology_file = format!(
            "/sys/devices/system/cpu/cpu{}/topology/thread_siblings_list",
            cpu_id
        );
        if let Ok(sibling_data) = fs::read_to_string(Path::new(&topology_file)) {
            for entry in sibling_data.trim().split(',') {
                if let Some(parsed_id) = entry
                    .parse::<usize>()
                    .ok()
                    .filter(|&id| id != cpu_id && id < 512)
                {
                    *sibling_slot = parsed_id as i32;
                }
            }
        }
    }

    let rodata = skel
        .maps
        .rodata_data
        .as_mut()
        .context("Failed to access BPF rodata segment")?;
    rodata.perf_core_mask = perf_mask;
    rodata.eff_core_mask = eff_mask;
    rodata.smt_partner_map = smt_siblings;
    rodata.nr_perf_cores = perf_cores.len() as u32;
    rodata.nr_eff_cores = eff_cores.len() as u32;
    rodata.base_quantum_ns = args.slice_us * 1000;
    rodata.cluster_capacity_limit = 8;
    rodata.total_online_cpus = *NR_CPU_IDS as u32;
    rodata.debug_logging = args.verbose >= 2;

    skel.struct_ops.optima_ops_mut().flags = *compat::SCX_OPS_ENQ_EXITING
        | *compat::SCX_OPS_ENQ_LAST
        | *compat::SCX_OPS_ALLOW_QUEUED_WAKEUP;

    let mut skel = scx_ops_load!(skel, optima_ops, uei)?;
    let _attached_handle = Some(scx_ops_attach!(skel, optima_ops)?);

    info!(
        "{} attached successfully to Linux kernel sched_ext!",
        SCHEDULER_NAME
    );
    info!(
        "Active Scheduling Policies: Density-Gradient Ordering, Saturation-Gated Clustering, Adaptive Quantum"
    );

    let termination_requested = Arc::new(AtomicBool::new(false));
    let term_signal = termination_requested.clone();

    ctrlc::set_handler(move || {
        info!("Termination signal caught. Safely detaching scheduler...");
        term_signal.store(true, Ordering::Relaxed);
    })
    .context("Error registering signal handler")?;

    let mut previous_telemetry = OptimaTelemetry::default();
    while !termination_requested.load(Ordering::Relaxed) {
        if uei_exited!(&skel, uei) {
            break;
        }

        if args.stats > 0 {
            thread::sleep(Duration::from_secs(args.stats));
            if let Ok(current_telemetry) = aggregate_telemetry(&skel) {
                let delta = current_telemetry.compute_delta(&previous_telemetry);
                let mut stdout_handle = std::io::stdout();
                let _ = delta.display_summary(&mut stdout_handle);
                if args.verbose > 0 {
                    let _ = delta.display_verbose(&mut stdout_handle);
                }
                previous_telemetry = current_telemetry;
            }
        } else {
            thread::sleep(Duration::from_secs(1));
        }
    }

    info!("Scheduler unregistered. Restoring default Linux scheduling.");
    let _ = uei_report!(&skel, uei);
    Ok(())
}
