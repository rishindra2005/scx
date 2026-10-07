# `scx_optima`: Adaptive Asymmetric Multicore Scheduler

`scx_optima` is a high-performance Linux kernel CPU scheduler implemented via `sched_ext` (eBPF). Designed from first principles, `scx_optima` targets heterogeneous and asymmetric multicore architectures—such as AMD Zen 5 (Performance) + Zen 5c (Efficiency) processors, Intel Hybrid P/E-core architectures, and ARM big.LITTLE topologies.

## Key Design Principles

1. **Fixed-Point Density-Gradient Ordering ($\nabla G$):**
   Tasks are prioritized along a continuous density gradient $\nabla G_i = \frac{W_i \cdot 2^{16}}{\max(B_i, \tau_{\min})}$ where $W_i$ is task weight and $B_i$ is execution burst duration tracked via an exponential decay filter. Interactive and low-latency tasks advance through virtual time in $O(\log N)$ with minimal queuing delay.

2. **Saturation-Gated Cluster Allocation (SGCA):**
   Tasks are assigned across hardware clusters (`CLUSTER_PERF` vs. `CLUSTER_EFF`). Compute-heavy tasks are permitted to run at peak frequency on performance cores as long as performance queues have headroom. Only upon genuine performance cluster saturation are batch tasks demoted to efficiency cores, avoiding premature throughput degradation.

3. **Deterministic Lockless Preemption Evaluator:**
   When high-urgency interactive tasks wake up and all performance cores are busy, `scx_optima` evaluates candidate performance cores locklessly in kernel space. A preemption signal is issued if and only if the latency gain strictly outweighs task displacement loss and context-switching overhead.

4. **Contention-Adaptive Quantum Scaling:**
   Under heavy queue concurrency, quantum length dynamically scales ($Q = \frac{\text{base}}{1 + q_{\text{depth}}}$) down to $500\mu\text{s}$. This eliminates head-of-line blocking and micro-stuttering during multi-threaded bursts.

5. **Cache-Warm Synchronous IPC Fast-Path (`SCX_WAKE_SYNC`):**
   Communicating task pairs (e.g., socket loopback, pipes, database proxies) are preferentially scheduled on the waking CPU or within the same CCX domain, eliminating cross-cluster cache bouncing and Infinity Fabric latency.

## Building and Running

### Build from source:
```bash
cargo build --release -p scx_optima
```

### Run with default configuration:
```bash
sudo ./target/release/scx_optima
```

### Command-line options:
```
Usage: scx_optima [OPTIONS]

Options:
  -s, --slice-us <SLICE_US>  Base scheduling quantum in microseconds [default: 3000]
      --stats <STATS>        Live telemetry update interval in seconds (0 = disabled) [default: 0]
  -v, --verbose...           Verbose logging level
  -h, --help                 Print help
  -V, --version              Print version
```

## Author and License

- **Author:** Risheendra MN <rishindra.hackbox@gmail.com>
- **License:** GPL-2.0
