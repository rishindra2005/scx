// SPDX-License-Identifier: GPL-2.0
//
// Copyright (c) 2026 Risheendra MN <rishindra.hackbox@gmail.com>
//
// scx_optima: Build configuration and BPF skeleton generation

fn main() {
    scx_cargo::BpfBuilder::new()
        .unwrap()
        .enable_intf("src/bpf/intf.h", "bpf_intf.rs")
        .enable_skel("src/bpf/main.bpf.c", "bpf")
        .build()
        .unwrap();
}
