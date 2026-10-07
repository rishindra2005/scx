// SPDX-License-Identifier: GPL-2.0
//
// Copyright (c) 2026 Risheendra MN <rishindra.hackbox@gmail.com>
//
// scx_optima: Live Telemetry and Metrics Engine

use anyhow::Result;
use serde::{Deserialize, Serialize};
use std::io::Write;

#[derive(Clone, Debug, Default, Serialize, Deserialize)]
pub struct OptimaTelemetry {
    pub density_dispatches: u64,
    pub cluster_perf: u64,
    pub cluster_balanced: u64,
    pub cluster_eff: u64,
    pub preempt_eval: u64,
    pub preempt_triggered: u64,
    pub direct_dispatch: u64,
    pub work_steal: u64,
    pub overflow: u64,
}

impl OptimaTelemetry {
    pub fn display_summary<W: Write>(&self, out: &mut W) -> Result<()> {
        writeln!(
            out,
            "[scx_optima] Gradient: {:<8} | Clusters [P: {:<6} S: {:<6} E: {:<6}] | Preempt [Eval: {:<5} Trig: {:<3}] | Steal: {:<6}",
            self.density_dispatches,
            self.cluster_perf,
            self.cluster_balanced,
            self.cluster_eff,
            self.preempt_eval,
            self.preempt_triggered,
            self.work_steal
        )?;
        Ok(())
    }

    pub fn display_verbose<W: Write>(&self, out: &mut W) -> Result<()> {
        writeln!(
            out,
            "[scx_optima:detail] Direct Local: {:<7} | Steal: {:<6} | Overflow: {:<6}",
            self.direct_dispatch, self.work_steal, self.overflow
        )?;
        Ok(())
    }

    pub fn compute_delta(&self, previous: &Self) -> Self {
        Self {
            density_dispatches: self
                .density_dispatches
                .saturating_sub(previous.density_dispatches),
            cluster_perf: self.cluster_perf.saturating_sub(previous.cluster_perf),
            cluster_balanced: self
                .cluster_balanced
                .saturating_sub(previous.cluster_balanced),
            cluster_eff: self.cluster_eff.saturating_sub(previous.cluster_eff),
            preempt_eval: self.preempt_eval.saturating_sub(previous.preempt_eval),
            preempt_triggered: self
                .preempt_triggered
                .saturating_sub(previous.preempt_triggered),
            direct_dispatch: self
                .direct_dispatch
                .saturating_sub(previous.direct_dispatch),
            work_steal: self.work_steal.saturating_sub(previous.work_steal),
            overflow: self.overflow.saturating_sub(previous.overflow),
        }
    }
}
