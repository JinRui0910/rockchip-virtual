# Notes — PSCI bring-up beyond the first secondary (core2+) — open thread

Status at commit range after c3e9672 (E round, 2026-12-30):

Working (evidence: /tmp/lin6.log samples, wake traces):
- kernel PSCI v1.1 via source bl31 2.13 -> `CPU_ON(mpidr 0x100)` ->
  `rockchip_soc_cores_pwr_dm_on(1)` -> PMU2_CPU_AUTO_PWR_CON(1) write
  `0x00080008` -> machine wake hook `arm_set_cpu_on(aff,0xff100000,EL3)`
  -> hart runs `pmu_cpuson_entrypoint` (bl31 pmusram slice, loaded by
  source SPL as FIT atf-2 ✓) -> pm_flag==0 -> `bl31_warm_entrypoint`
  generic resume -> ERET -> `CPU1: Booted secondary processor 0x100` ✓✓✓
- arch timer PPIs wired (960+i*32+intid scheme), GICR layout == QEMU
  device layout (GIC-600AE interleaved 128K stride) — vendor 1 MiB dtb
  reg cell matches 8*0x20000 exactly.
- mp-affinity must be 0x100*i (vendor DT reg cells; GIC-600AE one core
  per cluster; bl31 plat_core_pos_by_mpidr = aff1>>8). QEMU default
  packing breaks redistributor match.

Broken (cpu2..cpu7): `CPU2: failed to come online` (5 s kernel timeout),
yet model wake fired and arm_set_cpu_on returned success.  gdb sampling
(t≈100 s):
  CPU#2 pc=0x08401200 lr=0x08407fb4  -> stuck INSIDE OP-TEE (tee text @0x08400000)
  CPU#3 pc=0x0005b16c lr=0x00052f94  -> stuck inside BL31 range
  CPU#1 running normally (kernel), CPU#0 kernel.
Hypotheses to discriminate next round:
1. bl31 `psci_cpu_on` for higher cores takes a different branch: check
   opteed per-cpu state (opteed_psci / `opteed_cpu_on_post` + tee
   `cpu_on` notification).  tee got core2?!  core2 stuck in optee
   secondary init waiting for something unmodeled (PL320 mutex /
   per-cpu tee stack bounds / console?).
2. tee std init enumerates 8 CPUs from its own fdt (abpack tee slice)
   but per-cpu range/stack table may be sized for fewer; watch
   0x8401200 loop variable.
3. bl31 psci `cpu_bonding_lock` contention: core3 stuck in bl31 range
   near plat_spin (0x52f94 = rk plat_spin? re-check nm of bl31.elf).
Tools: -gdb tcp + thread apply all bt-less sampling (pc/lr/x29),
bl31.elf ELF symbols: build/rk3588/release/bl31/bl31.elf (0x40000 VA
mapping: elf vaddr already == runtime VA? verify kimage offset),
optee elf/dwarf at tmp/work/optee build dir.
Also: kernel tolerates the failures (brings up 2/8 and continues) — not
needed for the E init milestone, needed for a "SMP 8" product story.

Quick discriminator idea: same experiment with optee removed from the
FIT (plain bl31->proper chain): if cpu2+ then come up, optee state is
confirmed as the blocker.
