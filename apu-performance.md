# GSys LibreCore APU performance worklog

## 2026-12-13 - S0: evidence before lowering

Fork HEAD `53c5c0be6` (pre-existing local V3Case.cpp edit). Paths below
are relative to the parent LibreCore checkout. Follow
`agents/guides/AGENTS-verilator-performance.md` sections 54-56 and 66.

- Existing local diagnostic `/home/etcim/apu-out/gpos_tri-fix1.log`:
  `ue_gpos_tri_1` reached an 8-beat read at 866965, busy cleared at 866982.
  FAIL CK_PAGES 58 vs 42 at 940818; 26 cases, 17175 checks, one error.
  Instrumented, not a speed baseline. No inference yet about the cause.
- Cold object directory: 2 x 65536 single-write rows. Separate simulated
  startup cycles from host cost per cycle. Measure the normal and WorkSink=0
  instance costs before attributing any saving to fixture separation.
- `V3Partition` emits `sentinel_<region>` while the tuning collector looks
  for `sentinel_sched*`. A serial replay need not have any MTask snapshot.
  Missing evidence is not a zero-hit measurement.
- First slice: fix discovery, then use the existing authenticated native
  DB plus per-capture sidecars to shortlist self-cost and possible callers.
  No model-specific compiler rewrite or new profiler.

### S0 results - existing artifacts only

`/home/etcim/apu-out/vgsys-hb/Vtb_g6lc_apu_vgsys` SHA-256
`dbc13438287d48d871c46c55da0020a041097cafa017d6b50455c2b61c3e28b1`.
No authenticated capture connects the ELF to the prior log; keep these
observations separate.

1. Counting `^BUSY-SET` with `otq=2 ` in the log gives 131072 edges from
   t=14 to 786447. That interval spans 83.6% of cycles to CK_PAGES, not
   necessarily 83.6% of wall time. Twelve `beats=8` busy edges occurred
   within the tracer window. Do not train or qualify against this FAIL.
2. `nm -S --size-sort --defined-only` reports NBA TOP 22 and 49 each
   `0xa5367` bytes. In `DepSet_h8872b541__{13,32}.cpp` the functions
   reference `i_dut` and `i_ws0` respectively (149860 instance references
   each, all under i_sh). `DepSet_h9b0ad09d__15.cpp` dispatches them
   under NBA triggers 3/4; both corresponding ACT expressions include
   posedge clk. This is static evidence of duplicated code, not proof
   of equal execution cost or interchangeable bodies.

### S1 - observation and shortlist

- `verif/regress/remote/g6lc_hyp8_tuning.py`: discover by compiler prefix,
  dispatch by JSON schema, preserve region and phase counts, report peak
  per-phase DFG matches rather than summing phases. Hash snapshots into
  the overlay identity. Reject broken snapshots instead of recording zero.
- `g6lc_sentinel_execution.py` consumes section 56's existing databases
  read-only. It checks matching stored ELF identities and mapped instruction
  ownership, ranks each function once per event and includes the top five
  sampled IPs. Paths are static possibilities, not sampled stacks. Reviewed
  bindings are context, never exclusive cost. No new disassembly parser.

From `verif/regress/remote`, after the section 56 capture:

```sh
python3 -B g6lc_sentinel_execution.py --native-db native.db --capture capture.db --event instructions:u --limit 10
python3 -B -m unittest test_g6lc_sentinel_execution test_g6lc_hotpath_ingest test_g6lc_sentinel_index test_g6lc_hyp8_tuning
```

Windows and WSL: 19 passed, 5 Lua-dependent skips each. Tests cover shared
bindings, event isolation, missing coverage, bad IP/ELF, immutable DBs,
phase separation, region filenames and malformed snapshots. Local WSL
has no `perf` on PATH. No live profile or simulator speedup measured.

### Next gates

1. Isolate CK_PAGES with matched tape/golden hashes and burst off/on.
   Check the 16-page difference against allocations, not a guessed offset.
2. On the proxy compare probe-free dual vs normal-only elaboration with
   identical flags, affinity, tape, simulated cycles and checks. Keep a
   separate negative WorkSink arm. Measure cold start and useful replay
   separately; use one native index per ELF and one sidecar per capture.
3. Only promote a generic lowering after a measured hotspot, a portable
   differential oracle and a held-out integrated improvement. No ordering
   changes from retained waits alone.

## 2026-12-13 - S1b: remote DFG and execution separation

Proxy `ovh_calltorch`, `/opt/testharness/runs/apu-sentinel-qlaqua` (D below).
Existing perf, binutils, GCC 13 and toolchains/lua-5.4.7 worked without
system changes. Installed analysis scripts in the isolated run directory.
Four unrelated Variane jobs active: single model pinned to CPU 3, no
quiet-host or release claims. `policy4` ran all 28 Python/Lua tests with
no skips. Initial staging missed recovery.lua and hyp8_mc_sleep.lua;
the complete bundle includes both. Windows: 22 passed, 6 Lua skips.

### Frozen control, not current NR1 qualification

Cached VGSYS opt1/opt2 `__verFiles.dat` point to
`apu-leaf-20261123T124709-f6a920de1110/source`, fork 5.008-g6lc-clkskip.
These predate the current bench. Use that snapshot's `verif/tb/apu` as cwd,
`+vec=ue_gpos_tri_1`, not a mixture with current goldens. `D/images` and
`D/vectors` contain hashes. Both perf captures and all four timed runs:
26 cases, 17173 checks, 798773 cycles and zero maximum ULP. No CK_PAGES
waiver; the instrumented current-tree failure above remains open.

| ABBA arm | Effective generated fast C++ | task-clock seconds | instructions:u (billions) |
|---|---|---:|---:|
| a1 | -O3 followed by -Os | 87.892 | 240.134 |
| b2 | OPT_FAST=-O3 | 61.632 | 192.033 |
| c2 | OPT_FAST=-O3 | 61.521 | 192.033 |
| d1 | -O3 followed by -Os | 96.474 | 240.120 |

`D/abba/*.stat`, `perf stat -x, -e instructions:u,cycles:u,task-clock`.
8665 vs 12972 simulated cycles per CPU second (1.497x, 20.03% fewer
instructions). Existing recipes, not an incremental gain over PGO. CPU
time varies under load; compare instruction counts separately.

### Native and structural evidence

`perf record -e instructions:u -c 3000007 --buildid-all` on each cached
model. Section 56 ingest to `D/native/{1,2}.db` + `{1,2}-cap.db`. First
batch stopped before capture 2 finished; reused its native index after PASS.
`D/policy4/final{1,2}.json` contains symbol cohorts with unresolved and
other-DSO periods retained in the denominator. These are literal symbol
groups, NOT reviewed source bindings, sampled stacks or removable cost.

| Self-weight | opt1 | opt2 |
|---|---:|---:|
| primary instance names | 36.73% | 45.28% |
| WorkSink fixture names | 33.48% | 40.68% |
| trigger proxy names | 8.20% | no separate symbol sampled |

The trigger proxies may inline. The fixture is the leading separate
bench experiment; do not skip it automatically on the strength of its name.

Separate `--cc --timing --assert --dumpi-sentinel 1` observation on the
same historic RTL, not an ID map to either cached ELF. 84 snapshots,
6.2 MiB. `D/policy4/final.json` keeps module, phase, operand and members.
Pre-inline: 62 shared decode groups, 25 shared guards, 15 decode reuse
probes. Post-inline: 80, 40, 0 respectively. Do not sum phases. Ten
reuse probes in shwave; one compares a two-bit rf_tile_w to constants
64 times at line 2482. At most four binary keys, not 64 independent
lanes. The dump does not provide constant values or prove legal sharing.
Pre-inline first CSE already eliminates 2427 expressions model-wide;
no evidence yet for another native bit-pack or comparison rewrite.

### Opt-in selective build

From `verif/regress/remote` with a fresh split Mdir and separate output:

```sh
python3 g6lc_hyp8_tuning.py "$mdir" --observe --plugin apu_vgsys_perf.lua \
  --prefix Vtb_g6lc_apu_vgsys --hot-make "$out/hot.mk" > "$out/probes.json"
make -C "$mdir" -f Vtb_g6lc_apu_vgsys.mk -f "$out/hot.mk" OPT_FAST=-Os
python3 g6lc_sentinel_execution.py --native-db "$native" --capture "$capture" \
  --event instructions:u --prefix Vtb_g6lc_apu_vgsys --plugin apu_vgsys_perf.lua
```

Lua selects exact function definitions, Python resolves active translation
units and refuses missing/ambiguous matches. No default or PGO changes.
`make -n` confirmed only the selected objects append -O3. Fresh and cached
plans agree on `DepSet_h8872b541__{1,2}` (active trigger evaluation and
NBA dispatch). `D/selective` rebuilt those two TUs manually with the same
choice, private archive copies and `/usr/bin/g++` 13.3. Control `.text`
SHA-256 `fbf5b3feb18b5885fd83e5f98583cac0f6a8f27baaabd73d0c49033ad3d524b0`
matches opt1. Candidate text reported by `size` grew 8966839 -> 8982447
bytes; these are whole-TU changes, not isolated function speedups.

| Selective pair (candidate first) | Wall s | task-clock s | instructions:u | cycles:u |
|---|---:|---:|---:|---:|
| Two TUs -O3 | 98.71 | 98.643 | 222092089315 | 500088235317 |
| Rebuilt -Os control | 106.64 | 106.628 | 240134428920 | 543034138040 |

Both PASS, 26 cases, 17173 checks, 798773 cycles. 7.51% fewer retired
instructions and 1.080x wall throughput on this pair. Wall time movement
between control runs is larger than this difference. Keep experimental:
repeat with reversed ordering and a held-out tape on a quiet host. This
is for short builds with -Os, not additive to full -O3 or PGO. The next
high-value experiment is independent fixture elaboration, not more
pre-inline SIMD transforms. Preserve the negative test as a separate arm.

## 2026-12-13 - S1c: cross-tape walkback

Remote proxy `ovh_calltorch`, `/opt/testharness/runs/apu-walk-sn9XOz`.
Used read-only native indexes from `apu-sentinel-qlaqua`. Verified both
original ELFs; reingesting with 100 elapsed-time bins gave zero `sample`
differences (`EXCEPT` both ways) vs both original sidecars. No simulation
phase labels inferred. New single-thread positive copy replay on CPU 3,
same historical opt2 ELF, `perf record -e instructions:u -c 2000003
--buildid-all` vs original triangle period 3000007. `copy.sha` identifies
the model and vectors, `copy.log` PASS 40 cases, 1639 checks, 733653
cycles, zero maximum ULP. Busy host: no wall comparison. This is an
independent tape for block selection, not a held-out PGO training set.

| Metric | ue_gpos_tri_1 | ue_cpos_imm_copy_1 |
|---|---:|---:|
| Sample period / simulated cycle (all DSOs) | 240425.6 | 240427.4 |
| Primary symbol share | 45.28% | 45.23% |
| WorkSink fixture symbol share | 40.68% | 40.83% |
| Windows with fixture share >38% | 99/100 | 99/100 |
| Self-weight of functions with eval_nba as sole indexed parent | 73.28% | 73.43% |

The last row overlaps the instance rows. Parent context uses only indexed
direct calls/tail jumps, never a stack or time spent in dispatch. Counts
are sampling estimates including startup; the two tapes may share a long
prefix. Resolve initialization vs useful work with explicit phase markers,
not the different NR1 log. Keep unmapped/other-DSO weight in denominators.

### Walkback and holdout

From the remote run directory (`N=../apu-sentinel-qlaqua/native/2.db`,
`M=$HOME/.cache/librecore/apu/vgsys-opt2/sim/tb_g6lc_apu_vgsys`):

```sh
python3 analyze_objdump_hotpaths.py --elf "$M" --native-db "$N" \
  --perf copy.perf --time-bins 100 --db fresh-copy.db
python3 check/g6lc_sentinel_execution.py --native-db "$N" --capture 2.db \
  --holdout copy.db --event instructions:u --limit 50 --elf "$M" \
  --debug-elf debug --plugin apu_vgsys_perf.lua --prefix Vtb_g6lc_apu_vgsys
```

`validation.json`: rank functions on triangle only. Within each, take
basic blocks by descending period until >=90% of self-period. For the top
50 functions the selected blocks contain 50334/812803 static instructions
(6.19%) and retain 79.43% of these functions' sampled copy work, or
36.16% of the whole copy event. Weight by holdout self-period, not a
mean of percentages. Sampled footprint is neither executed coverage nor
dead-code proof. Instance pair `i_top__4` retains only 53.07/57.46%:
do not specialize the whole model to this tape.

`eval_step -> eval -> eval_nba -> i_top__13` is one static path. NBA
guards 0x87/0x88 dispatch primary/fixture. Recompiled only generated
`DepSet_h02805f26__{1,3}.cpp` at original GCC 13 flags plus `-g1`, relinked
a private archive; object text matched and linked `.text` VMA 0x4830,
SHA-256 `d8751ff89bc24ff906cfff63fe420cf820269eeae874f0594de9f89c8a5dbe21`
matched opt2. Partial line info covers 7.434B of 184.983B mapped `.text`
period on triangle. Both TUs point to raster f_asz nested bit tests at
2841, FMA classification at 3930, pump priority scan at 8218 and command
FSM at 9004. These are generated lines, not exact SV/DFG bindings. The
two 2841 lines together are only ~0.18% of total period. Static frontend
reference counts alone badly misrepresent this mixed function.

### Decisions

1. Prioritize isolated normal/negative fixture elaboration. Separately
   measure dirty-input frequency for repeated state-only predicates at
   region boundaries; never bypass NBA updates, resets, DPI or assertions.
2. Test profile-directed hot/cold block placement against existing PGO,
   not just -Os. Measure i-cache/iTLB misses and cycles, include a longer
   draw and invalidate the hypothesis if locality does not improve.
3. For priority scans investigate maintaining a candidate mask on producer
   changes plus first-set selection. Require complete write/alias coverage,
   identical tie order and zero-mask handling; no rewrite based on IPs.
4. No compiler or model changes, no speedup claimed. 29/29 remote tooling
   tests; Windows 23 passed, 6 Lua skips. Tests reject address drift,
   ambiguous double charging, window corruption and a mismatched holdout.
   Tooling only: no RTL timing, config, DTS or silicon interface impact.

## 2026-12-13 - S0/P1/P4: current-tree VGSYS fixture isolation

Proxy `ovh_calltorch`, `runs/apu-isolate-wULTbN`. Four concurrent two-thread
simulations; new models single-threaded, timed replays pinned to CPU 3.
Use `bench/bench.sha` (613-file closure, verified; manifest digest
`d968443c24f40040ebd85eb97004611bc3f1deea46f708f7c32d877778d4ad90`),
NOT the separate bulk `source.sha` (five scripts changed during upload).
Regenerated tapes are in `golden/verif/tb/apu`, initial five hashes in
`goldens.sha`. Neither the old cached ELFs nor the old tapes are controls.

**Page mismatch resolved, without changing the check.** `25b9d43e8` changed
both golden allocations from 65536 to 131072 bytes. Old triangle EK_PAGES
was 26 then 42; regenerated is 26 then 58. Observed private scratch
request 131072 B; difference = 16 pages at 4 KiB. The command stream also
changed, so regenerating just the expected count would be wrong. Local
and remote triangle SHA-256 agree (hex `009fc49897919b31...`, exp
`8628eb3d4ba2ee9a...`). Also regenerated both PGO inputs and WorkSink
tape. Other old vectors have not been qualified. Regenerate ignored hex
and tracked exp/json together using `vn_vectors/regen_vectors.sh`.

**Cold, matched ABBA.** Same repository Verilator 5.008 executable under
`6cbbde6*/pgo-69aec2*/bin` (external override; compiler PGO unverified),
GCC 16.2, --timing --assert, --inline-mult 500, --output-split-cfuncs 2000,
native ISA, FAST/SLOW/GLOBAL -O2/-O1/-O2, no simulator PGO or LTO.
First strict build rejected three unrolled unsigned comparisons. Matched
diagnostic builds used -Wno-UNSIGNED; runner uses scoped line waivers,
including the later zero vertex aperture case, not a global waiver.
One balanced pair of pairs per tape; mean wall seconds, retired user
instructions and user CPU cycles in billions. This is a matched compiler
experiment, not the stock 5.008 runner's legacy unlimited inline control.

| Tape | Arm | Cases/checks | Sim cycles | Wall s | Ginst | Gcycles |
|---|---|---:|---:|---:|---:|---:|
| ue_gpos_tri_1 | dual | 26/17175 | 807151 | 45.931 | 191.577 | 233.564 |
| ue_gpos_tri_1 | single | 26/17175 | 807151 | 10.694 | 97.147 | 54.169 |
| ue_cpos_imm_copy_1 | dual | 40/1641 | 743627 | 42.381 | 176.524 | 216.079 |
| ue_cpos_imm_copy_1 | single | 40/1641 | 743627 | 9.410 | 89.525 | 47.636 |

All eight PASS, maxulp=0. Wall ratios 4.295x/4.504x, instruction ratios
1.972x/1.972x. Removing a whole instance changes code generation and
locality too: the historical 1.69x constant-other-cost estimate is not
a bound on this build. ELF SHA prefixes and GNU size text bytes:
dual `c0e95f76436faa68` 10727307, normal `8edb0c8255a29048` 6085854,
negative `20660f9ad67e5344` 6082583. Building both separate binaries
does not save aggregate disk space. The normal -j3 build took 144 s;
different job counts and cache state preclude a build-speed comparison.

Dual vs dedicated `neg_worksink0` both PASS 77/3156/798475, including
fault, fence and recovery; both wrong-arm mutations failed at time zero.
Normal vs dual `neg_reset` PASS 36/2066/717285. An initial missing
transport tape gave a false PASS (0 cases, 8 checks): excluded, and
runner/training now reject missing readmem inputs. `ue_gpos_fsubocopy_1`
normal PASS 27/17252/814869. Separate NR1 single burst-enabled triangle
`a6507f15c3ae3895` PASS 26/17175/940880, maxulp=0, 121.330 Ginst.
The extra simulated cycles are not a host optimization.

**Warm-directory development mode.** A separate -O3 observation build
`4b9e1fd4cf558918` (374 s at -j1) seeds zeroed backing memory with a
valid object magic and epoch zero before releasing reset. DUT executes
its existing epoch-increment path. Cold accepts 131072 directory clears
and requests epoch one at cycle 655988. Warm accepts none and requests
epoch one at cycle 63. Require persisted and internal epoch one. No RTL
or reset bypass. Restrict to positive single-instance tape development.

| Same-ELF ABBA | Cold cycles | Warm cycles | Cold s | Warm s | Latency ratio | Sim cycles/s ratio |
|---|---:|---:|---:|---:|---:|---:|
| triangle | 807151 | 151873 | 10.767 | 2.122 | 5.075x | 0.955x |
| compute copy | 743627 | 88349 | 9.566 | 1.323 | 7.231x | 0.859x |

Checks, cases, ULP and cycle-stripped page-request/publication sequences
match within each group of four. Extra graphics-copy PASS at 159591
cycles. This skips simulated startup work, not an improvement in native
throughput. Do not multiply these ratios by fixture results. Cold runs
remain mandatory for initialization, lifetime, timing and release evidence.

### Mechanism decisions

- P5: current pump already uses packed masks plus `f_ctz64`. Isolated
  `run-apu-priority.sh` compares incremental dirty lanes and first-set
  reuse against independent scanning. 16388 checks, 4100 dirty evaluations,
  2841 selections on synthetic repeated inputs. Missed lane-zero invalidation
  fails immediately (64 vs 0). Not a measured production speedup.
- P6: matched normalized dual ELF symbols (strip mangled name length and
  instance path). Of 362 NBA pairs only one had identical bytes (4345 B);
  11/120 settle pairs (40478 B). Reject blanket code folding; neither
  equal bytes nor equal symbol shapes prove relocation or alias safety.
- P7: disabling trigger words changed two TUs (all other sources and
  headers compared equal), eliminated ten word tests, but produced an
  identical SHA-256 to n1 after rebuilding. Reject apparent 6.57% gain.
  Paired runner now refuses identical control/candidate images.
- P8: 84 historical DFG snapshots, 211 structural groups. 98 post-inline
  groups touch observable storage; 16 shared decodes and 6 shared guards
  have no flagged frontier hazard. None prove storage epochs. No SIMD,
  automatic suppression or live reordering justified by these alone.
- P10: `g6lc_sentinel_index.py SNAPSHOT --ready-sets` on historical
  `hyp8-retire8-recheck-a2a8668-sentinel` / `hyp8-wave8-sentinel-v1`
  NBA graphs: two lanes each, 62/55 edges, 11/10 waves, max 6/5 ready.
  Static graph only; not VGSYS serial trigger domains or measured gains.

### Reproduce on an isolated proxy worker

```sh
export APU_VGSYS_OUT="$PWD/out" VGSYS_SPLIT=1
bash verif/tb/apu/build-apu-vgsys.sh
# Full runner routes neg_worksink0 to sim-ws0; direct runs use sim otherwise.
# VGSYS_NONEG=1 omits sim-ws0. APU_MP_BURST=1 selects NR1.
# VGSYS_OBSERVE=1 enables phase logging in the single normal model.
python3 verif/tb/apu/apu_replay_pair.py --tb verif/tb/apu --cpu 3 \
  --baseline "$dual" --candidate "$single" --session ue_gpos_tri_1 --out new-pair
python3 verif/tb/apu/apu_replay_pair.py --tb verif/tb/apu --cpu 3 \
  --baseline "$single" --warm-directory --session ue_gpos_tri_1 --out new-warm
```

Use identical codegen settings for paired binaries. Historical timings
above used simulator PGO off; the normal repository PGO default remains
unchanged. No production RTL, clock/reset, config, timing path, area,
DFT, ISA, DTS or silicon interface change. Testbench and MIT tooling only.

### Follow-up gates on the same worker

- Strict scoped-waiver build `ordered2` (`3d21a37fd802fab7`, final bench
  SHA prefix `7bebfcfe4db67321`, burst and ordered quads enabled) PASS:
  triangle 26/17175/940880, compute copy 40/1641/874710, ordered interlock
  27/17329/939332, all maxulp=0. Epoch request cycle 786458, 131072 clears.
  The cycle-stripped triangle page/publication sequence hash
  `8385f26d99b855ef...` matches the earlier observed burst-off model.
  Small geometry (256 entries, 256 KiB payload, -O0 diagnostic) bind-full
  31/844/62841 and evict-full 43/1264/76131 both PASS. These are directed
  single-arm checks, not a full dual differential suite.
- P2: background priority mask nonempty and change counts both zero in
  940874, 874704 and 939326 clock samples respectively. This is below
  the 2^20 periodic refresh interval. Do not infer permanent inactivity,
  within-cycle stability or exact native execution cost. A longer run
  crossing refresh and a fault/kill workload are needed before adoption.
- P3: standalone `perf stat` triangle dual vs normal L1 instruction-cache
  misses 800257608 vs 252078127, iTLB misses 338676769 vs 34689182.
  Consistent with a locality benefit, not a causal attribution or PGO
  layout experiment. Identical-trigger A/A illustrates host noise.
- P9: isolated `g6lc_sentinel_plane.cpp` GCC 16 -O2, CPU 3, median of 3
  portable/BMI2/AVX2/AVX512BW 113.310/230.769/641.074/641.148 Mrows/s;
  per-bit oracle, checksum 94d15c65decf6bc6. No material advantage
  over AVX2 and no proven surviving hot APU plane; no ISA promotion.
- 30 remote Python/Lua Sentinel tests, 11 remote PGO/pair tests passed;
  one/two-thread compiler fixture emitted identical C++/headers with
  observation on/off. Final pair checker revalidated all 16 logs. No
  full repository verify, full regenerated suite, simulator PGO or LTO
  qualification. Remaining: native emission/epoch proof, phase-specific
  profiling, actual serial trigger-domain export, authenticated holdout
  task stamps and end-to-end promotion decisions. No compiler default changed.

### Second pass: measured native walkback and rejected shortcuts

Same isolated worker and run directory. The dual small bind/evict and
dual ordered interlock reruns now match the directed single-arm counts
and cycles above. The remaining interlock variants ran on the ordered
single model against the variable-shift candidate, not on dual. Entire
logs matched (`refill` 31/17610/1102834, `recover` 28/17453/988675,
`write` 28/17453/988969). Refill crossed the refresh interval: two mask
changes, eight nonempty samples in 1102828; none during the initial
786451 samples. This falsifies a permanent-empty specialization.

**P3.** Rebuilt two TUs (`h8872b541__13`, `h9b0ad09d__0`) from n1;
control ELF byte-identical. Trained only those objects on triangle,
then applied profile-use, block partitioning and LTO to the two. Compute
holdout 743627/1641 unchanged in all eight runs. Discard first order's
wall times: both processes shared CPU 3. Reverse order on CPU 2 gave
1.042x wall, only 0.43% fewer instructions in both orders. No promotion;
this was not whole-model PGO/LTO.

**P8/S6.** `apu_replay_pair.py --profile` now runs fresh pinned captures
outside the ABBA interval, builds read-only native indexes and SQLite
sidecars, and ranks with Lua cohorts. First capture rejected for missing
build ID. Relinked ordered2 objects with `-Wl,--build-id`, SHA
`426037127331cdac...`; recaptured both. In `traced/`, cold/warm triangle
940880/155168 cycles, 17175 checks each; 5.900x latency, 0.973x cycles/s.
NBA direct children 81.31/79.55% of instruction period. Warm-selected
blocks (16837/230190 static instructions in top 50 functions) retained
83.13% of those functions' cold sample weight. A shared normalization
helper named for lane zero had 3.10/2.93% self weight. Multiple lanes
call this one body; never charge it to lane zero alone.

Optional `native_ips` + `storage_epoch` on a reviewed DFG binding require
an instruction owned by the bound symbol in the matched image. Shared
IPs go to ambiguity, not to each region. Labels are reviewer assertions,
not compiler proofs. Historical compatibility run: all 185016431704
mapped instruction period unbound; zero invented native candidates.

**Generic shift probe.** The hot helper contains variable 77-bit left
normalization and constant shifting. `VL_SHORT_SHIFT` is opt-in on GNU
compatible hosts with 128-bit integer support. `g6lc_short_shift.cpp`
checked 532480 cases per implementation with UBSan, including high
padding, boundary shifts, dirty inputs, huge counts and canaries.
Rebuilt controls matched the profiled ELF byte-for-byte. ABBA results:

| Change | Triangle throughput | Copy throughput | Decision |
|---|---:|---:|---|
| Only two helper TUs | 1.071x | not run | preliminary |
| All 19 shift TUs, including constants | 0.936x | 0.985x | reject |
| Exclude compiler-known constant counts | 0.994x | 1.050x | opt-in only |

Last image `bf52fac3720c4608...` saved 3256 text bytes, retired about
0.34% fewer instructions on both. No reliable net wall gain. Same
940880/874710 cycles, 17175/1641 checks and phase sequences. The measured
change does not justify broad promotion or a claim of generic speedup.

**P10.** Diagnostic `g6lc_sentinel_stamps.py` over the 24-round-work
two-lane MTask fixture. ELF `a675ae972bc2bb04...`, schedule
`007a1d31bc845c17...`, verified before/after each capture. Uninstrumented
and both traced runs checksum `71e94024`. Each capture 128 complete
rounds x 22 tasks; neither training direction found a beneficial legal
adjacent swap, so no candidate to validate or deploy. Not a serial
VGSYS compiler graph. 32 remote Sentinel tests passed. Tooling and
host runtime only: unchanged silicon timing, reset, DFT and ISA contracts.

## 2026-12-13 - MC to APU: selecting native families by measured work

Remote proxy `ovh_calltorch`, `runs/mc-apu-Wl8hwi`. No MC workload
was launched or altered; four concurrent simulations were active. An
overlap refusal was respected. MC evidence below is read-only inventory
and static DFG analysis, **not** a new MC cycles/s comparison.

### Two distinct MC recipes

`Flist.hyp8_mc_sim` selects the hyp workspace, not the normal APU tree.
The local MC config declares four dual-hart cores, eight issue ports,
two commit ports, 128 branch checkpoints, OoO and filtered coherence.
The two host lanes in the observed recipes are not guest core counts.
The harness pre-verilation Lua flags and the post-emission make overlay
are independent. Inspect the `__verFiles.dat` command, actual use-stage
compile log and `hyp8-packed-tiled/manifest.json` together.

- `work/work-ver-hyp8-mcfix`: `--no-timing --assert -DG6LC_HYP8_MC`,
  `--threads 2 --unroll-count 256 --unroll-stmts 131072`, `-O3` Verilator,
  `-DVL_DEBUG`, four-core banked OoO harness, native ISA with
  `VL_SIMD_PREFER_512`, use-stage GCC `-O2 -fprofile-use`. Receipt
  `36885ffd89b8530b...` says packed-tiled, not the extended Lua policy.
  540/2061 fast core DepSet objects have native overlays (430 packed
  rows, 110 tiled columns); 3414/12402 hits respectively on fast objects.
- `runs/hyp8-wave8-sentinel-v1/output/model`: archived Lua policy
  `hyp8_mc_sentinel.lua` SHA `18e88bda811fc458...`, receipt
  `1b549e6f9af934d2...`. Added `-fclock-skip-sink`,
  `-fdfg-peephole-pack-bitwise-mux`, `--dumpi-sentinel 1`; six sink
  groups, 20 deferred calls, 33 dropped triggers. 1441/1905 fast core
  objects have overlays. Fast-only counts: 116706 age comparisons,
  23395 assert-guard hoists, 10540 tiled columns, 4414 packed mux rows,
  3568 packed rows, 3334 strided columns, 700 wide guards and 24 scatter
  masks. 26 mixed objects, each counted once. Not a matched MC A/B:
  different sources, layouts and policies. Do not use `hyp8_mc_fast.lua`
  (`--no-assert`) as the assertion-enabled reference.

### Structural walkback

`g6lc_sentinel_census.py` scanned 529 archived MC snapshots in 15.34 s
with 39784 KiB peak RSS, including a 608 MiB graph. Counts by originating
file, line and operation avoid holding millions of Python vertices. MC
pre/post-inline totals: 3493863/2295962 vertices. Rename recovery accounts
for 2704482/1460093. Archive `6f58a2671eaa...` lines 381/391 correspond
to local `d5f0c1b5982d...` lines 388/398, not the same source revision.
The checkpoint-slot x port x physical-register publication loops gate
each payload bit by the same port enable. Two post-inline AND populations
of 229376 and 204800 plus CONCAT populations of 200704 and 179200 show
why packed row selection is attractive. Preserve OR semantics for multiple
writers, prior marks and recovery ordering. The reverse one-hot gather
uses columns, not that row operation. No RTL simplification inferred.

The 84 historical APU snapshots gave 15169/13003 vertices, just 2863/2616
from `fpnew_*` files. MC has no standalone FPNew DepSet family in either
inventory: source inclusion does not establish native boundaries. In the
APU the wave instantiates 32 FMAs and eight casts, div/sqrt and noncompare
units apiece. Many calls use a shared native body. Charge sampled self
period once, never multiply by the number of lanes, markers or call sites.

### Native family selection and ablation

Reused the earlier ordered burst single-model observation ELF
`426037127331cdac...`, GCC 16.2, assertions and timing on, native -O3/-O1/-O2,
no simulator profile-use in the **control**. Existing repository automatic
PGO already defaults to LTO; these are not improvements over that default.
Warm triangle selects and trains, cold copy is the independent workload.
The `apu-isolate-wULTbN/traced` warm/cold instruction captures attribute
39.29/40.57% to the 17 arithmetic objects. The warm-only 80% budget selects
seven, retaining 32.88/33.97% of the entire event. Manifest + Lua hash,
unique flat generated definitions, ELF/capture checks and a byte-identical
control rebuild gate the experiment. Clones and uncertain owners stay
outside the score. Function attribution is not proof of a DFG binding.

Cold ABBA and reverse orders, four observations per image/tape per paired
comparison. Controls and candidates pinned to the same CPU within a pair;
17-file copy replication used CPU 2 then 3, seven-file runs used CPU 3.
Rates are total simulated cycles / total wall duration; compare only
within rows. Cases/checks/cycles 40/1641/874710 copy, 26/17175/940880
triangle, maxulp zero and phase sequences equal.

| PGO, no LTO | Control cycles/s | Candidate cycles/s | Control Ginst | Candidate Ginst |
|---|---:|---:|---:|---:|
| Seven, copy | 73806 | 84745 | 107.643 | 102.697 |
| Seven, triangle | 72352 | 82709 | 115.772 | 110.374 |
| Seventeen, copy | 69541 | 83415 | 107.646 | 102.161 |
| Seventeen, triangle | 71648 | 82344 | 115.777 | 109.802 |

Seven-file control/generate/use rebuilds took 11.43/10.62/11.41 seconds
at -j1 excluding training, starting from an existing Mdir. SHA prefixes:
seven `2a2f971921e9bbed`, seventeen `65db9345fadcf349`. Recovery logs
match the latter at 988675 cycles. Separate triangle profiles assigned
46.90 -> 40.50 billion period to this family; the leading cast object
fell 10.76 -> 8.53 and shared FMA helper object 3.58 -> 2.44. These
are sampled containing-object estimates, not exact per-expression deltas.

LTO alone on 17 files **increased** copy instructions 2.57% for only
1.006x wall throughput. Combined selective PGO/LTO `cbc1bd15c6fc58bd`
reduced instructions about 2.2-2.3%, improving throughput 1.17-1.20x
in both orders. Interlock refill matched at 1102834 cycles; single-run
L1I/iTLB misses rose from 301.5/80.0 to 310.0/85.7 million. Reject an
explanation based solely on cache misses. Reusing counts from another
Mdir failed correctly; the corrected use build ran in its training Mdir.

The broader experiment trained all 127 generated files (200.93 s build).
GCC produced 124 counts. Strict use failed on the unprofiled VN formatter;
the other absent files were a constant pool and DPI stub. Recompiled the
three without PGO and verified identical control objects. Kept
`-Werror=missing-profile` for all 124 remaining units, profile-use,
block partitioning, `-flto=2`, 161.39 s use build at -j2. Result
`fb9ca47f7656da8a...`, 5015568 text bytes vs control 6267408. Direct
ABBA vs seventeen-file PGO: 1.489x copy, 1.573x triangle. Do not
multiply independent ratios. This is a near-whole-model experiment,
not a fully profiled runtime or a promoted production recipe.

### RT segment VGSYS-family-v1: does the broader build repay its cost?

Apply `AGENTS-rt-learning-philosophy-AGI.md` sections 5-9 and 11-12.
Object question: which compilation scope lowers fixed-work replay cost?
Method question: can the decision survive a new session, reversed order,
and independent reconstruction from retained evidence? Do not conflate them.

`direct-{ABBA,BAAB}-*` compared the original non-PGO control with the
124-object build on CPU 2. `apu_replay_transfer.py` rechecked binaries,
tapes, logs, phase hashes, counters, stable work and CPU, recomputing all
ratios without trusting `comparison`. Wall durations remain runner records,
not independently measured a second time. `judged-*.json` are summaries,
not new trials. All 16 runs passed, maxulp zero:

| Cold session | Control -> broad sim cycles/s | Instructions/sim cycle | ABBA / BAAB |
|---|---:|---:|---:|
| Compute copy | 67176 -> 125877 | 123064 -> 113843 | 1.900 / 1.848 |
| Triangle | 70894 -> 129131 | 123050 -> 113705 | 1.818 / 1.825 |

Refill logs matched byte-for-byte. One separate counter pair: instructions
135.76 -> 125.75 billion, host cycles 85.06 -> 43.59 billion, L1I misses
307.0 -> 240.0 million, iTLB misses 80.86 -> 5.11 million. The reduction
in instruction count alone does not explain throughput. This supports
testing layout/fetch pressure but does not isolate a single causal pass.

**Prospective transfer check.** Before `transfer-{ABBA,BAAB}` the stated
prediction was lower elapsed time, host cycles **and** instructions for
broad versus seven-file PGO on `ue_gpos_interlock_write_1`. Reject on
any matched-pair reversal, invalidate on work drift. This session was not
used to train or choose these builds; it was exercised in prior correctness
work, not a new model. Both orders supported the prediction: 1.566/1.599x,
81173 -> 128441 sim cycles/s, 117387 -> 113834 instructions/sim cycle,
988969 cycles, 28 cases, 17453 checks, maxulp zero, identical event hash.

**Countercase and decision.** Selective LTO alone regressed instructions.
Do not generalize "enable LTO everywhere". Seven-file PGO is a short-loop
candidate; broad PGO/LTO is a repeated-use candidate. At 4.484 s saved per
write replay, a hypothetical 340.29 s extra build needs 76 such replays.
This scenario subtracts successful generation/use times (362.32 - 22.03),
not a controlled build-cost experiment: different job counts, omitted
training, failed attempts and caching. Recompute for actual build reuse.
Invalidate on compiler, flags, tape, fixture, CPU or host-condition change.
No general method superiority, MC speedup, or production promotion inferred.

### 2026-12-13 - Auto-PGO comparison and serial dependency export

Same proxy root, `auto-5E1BPW`, request `c1d5f81f1505b0a4...`, ELF
`7819a6b1d9ed65db...`. Checked the repository auto-PGO receipt, binary
and all recorded log hashes. Fresh setup took 328.99 s at -j3, including
verilation, GCC instrumentation, cold compute/graphics-copy training and
profile use (128 profiles, LTO, 506 assertion guard hoists across 26 TUs).
The VN formatter had a missing-profile warning. This is not a matched
build-time comparison to the -j2 candidate. The first runner invocation
lacked `apu_perf` on PYTHONPATH; no runs counted until corrected.

Pinned CPU 2, ABBA and BAAB, identical ordered NR1 observation fixture and
regenerated tapes. Auto-PGO A versus `use124` B; training sets, runtime
compilation, overlay and X flags differ. No single-pass attribution.

| Cold replay | A -> B sim cycles/s | A -> B instructions/sim cycle | ABBA / BAAB |
|---|---:|---:|---:|
| Triangle | 126707 -> 128234 | 114337 -> 113704 | 1.007 / 1.017 |
| Compute copy | 127490 -> 128653 | 114382 -> 113847 | 1.018 / 1.000 |

All 16 runs matched prior cycles, checks, event sequence and maxulp zero.
Both retained-evidence verdicts were false for consistent improvement.
Keep auto-PGO: the large non-PGO-control gains do not transfer to this
baseline. New receipts record per-command elapsed ns and distinguish an
applied native overlay from a requested policy with no usable rules.
These receipt changes postdate this comparison; the timing fields exclude
locking, hashing and overlay planning and are not total setup duration.

`optimized-bIOLlO` contains separate use124 instruction profiles (not
auto-PGO). At address 0x70da40 nine names alias a single native entry.
The previous symbol-only ingest lost 5412 triangle and 5038 copy samples.
Exact `nm` entry aliases with unique symbol address and a verified
instruction at the reported offset recover all of them. Old sample rows
are unchanged, total event period conserved, other DSOs remain separate.
The triangle arithmetic cohort is 36.41%, not 31.38%; two shared div/sqrt
entries carry 2.77% and 2.27%. Entry aliases do not identify the caller,
lane or source expression. Mixed-owner objects receive no exclusive credit.

Scratch `serial-bin` rebuilt V3Order against the pinned compiler objects.
`--dumpi-sentinelserial 1` records simplified move dependencies before
edge deletion plus the actual completion order. `serial-on` and `serial-off`
matched all 149 generated C++/header hashes. One/two-thread compiler
fixtures also matched. NBA: 61425 vertices, 110149 edges, 42486 forwarding
vertices, 18939 logic vertices, 10 domains, 170 scopes, 13 domain changes,
longest chain 69. Domain 3 contains 16105 logic vertices. Active: 313/466
vertices/edges. Settle: 11074/17331. Serial IDs are local to their graph;
the SQLite sidecars store the NBA graph as separate context, not an IP
binding. No cross-region ordering, epoch proof, suppression or dynamic
trigger frequency follows from these counts.

### Large-gain screen: repeated NBA state (2026-12-13)

Proxy `mc-apu-Wl8hwi/repeat-0zBb3H`. Target >2x fixed-work throughput
or <30% of baseline instructions. On use124, floating-point symbols alone
accounted for 28.86/30.39% of sampled host cycles (triangle/copy). Including
non-FP `nba_sequent` symbols gives 84.42/84.64%. This motivates joint
producer-side change detection, not another leaf arithmetic shortcut.

`g6lc_repeat_probe.py` generated a private make overlay from the original
ordered2 Mdir with `compute_families.lua`. Diagnostic `b5d6088d8f1a890a...`
compiled 41 modified units at -O1, 287 functions, 52366 direct member sites.
It compared the same object's entry N, exit N and entry N+1 every 1009 calls.
Both stdout logs matched the corresponding uninstrumented use124 cycle
captures byte-for-byte, including maxulp zero. Probe time is not benchmark
evidence. No body was skipped. `g6lc_repeat_rank.py` weighted sample
fractions against independent cycles:u and instructions:u captures on
use124, not the production auto-PGO receipt. Folded bodies use the minimum
across all observed aliases; missing aliases exclude the body.

| Tape | Matched host cycles | Stable proxy cycles | Stable proxy instructions | Cycles without known omissions |
|---|---:|---:|---:|---:|
| Triangle | 75.41% | 66.06% | 70.58% | 11.24% |
| Compute copy | 76.15% | 67.48% | 70.61% | 11.09% |

These are cross-build screening estimates, not probabilities or bounds on
actual savings. They assume comparable cost per invocation, can miss
periodic changes, and exclude neither effects nor intermediate writes.
235 definitions have known omitted members or indirect references. Even
the other 52 lack a compiler proof. To double throughput with unchanged
clock rate and no guard cost requires recovering over 74-76% of the cycle
proxy. Reaching 30% residual instructions would require about 99% of the
instruction proxy. Five or ten times throughput is unsupported here.
Reject per-function byte comparison as a runtime solution. Prioritize
producer-group invalidation with full write coverage and sub-function
partitioning; retain an always-evaluated path for effects. Test paid
guard overhead against the auto-PGO image before claiming a gain.

## 2026-12-13 - Final emission, matched build cost and Venus regressions

Remote scratch root `ovh_calltorch:/opt/testharness/runs/mc-apu-Wl8hwi`.
The PGO comparisons and lineage captures below **precede** the Venus RTL
repairs. They are not performance numbers for the repaired tree.

### P8 and P2: scope of proven work

`epoch2-study` used compiler `bdb9fc5abdd736ff38da61428bb87e06aa8b5dab8c22815a2875781454274de1`.
The emitter accepts scalar direct members, including already-scheduled
delayed stores, with a closed RHS operator list. Unmarked code breaks
local version chains. The guarded copy compares all input values before
the assignment and always stores the result. On the probe, overwriting
the destination between edges still matched the control for 4,096 edges;
dropping the y comparison diverged. Empty candidate sets are valid.

Across 149 units, 1,321 screened sites in 68 of 403 NBA functions fell
to 291 in 39 after excluding conditional expressions (a key must not read
an untaken arm). Matching *whole* symbols in `use124` represented 14.29%
and 13.77% of sampled cycles, 14.09% and 14.00% of instructions, for
triangle and copy respectively. This is cross-build context, not measured
removable work. Do not promote scalar caching or use it to skip stores.

`origin/bin` SHA-256 `2dbdad313fc4decca55d9114f0fe622015b3f32c9918433c7b5792049239eb07`.
`origin/origin.sha` binds optimized snapshots, emission, compiler and
the `-O3 -g1` non-PGO replay ELF
`88e4acd93f40fd9a2e04c8a8758171bb5d3c6737a308ba67cbe62294a14cdb9d`.
1,349 marked assignments, 14,709 body lines. All 149 units compared
equal after removing origin comments. Both replay stdout captures matched
their controls. Single/multi-origin instruction periods as a share of all
events: 2.424/3.466% triangle, 2.569/3.698% copy. The largest single
context was rounding ADD 503 (0.283/0.386%). A source location inherited
through AST rewrites does not prove expression survival or native fusion.
Do not combine these shares with the scalar census, or claim a complete
producer epoch. The 2x and <30% gates remain open.

### Native compilation cost

`native-cost/comparison.json`, `cost-plan.json`, `auto-5E1BPW` emission,
three make jobs, empty object directories, no ccache, identical two
training tapes and event hashes. Seconds, excluding Verilation:

| Scope | Generate | Train copy | Train graphics | Use | Total |
|---|---:|---:|---:|---:|---:|
| Seven arithmetic objects | 135.99 | 18.49 | 25.55 | 5.98 | 186.01 |
| Broad (131 objects) | 176.40 | 35.42 | 40.02 | 135.85 | 387.69 |

The selective arm rebuilt seven objects; the broad arm rebuilt 131
and emitted 128 nonempty profiles with one missing-profile warning.
Eight cold ordered-write holdouts matched 988,969 cycles and 17,453
checks each. Broad vs selective ABBA/BAAB wall ratios 1.520/2.092,
host-cycle ratios 1.513/2.124, instructions/sim cycle 114,438 vs
118,881. Overlapping regression traffic and run-order spread rule out
a precise crossover prediction. This is not a speedup over auto-PGO.
Retain the baseline. No hardware timing effect from these host tools.

### S6: current Venus directed runs (not a promotion gate pass)

`regen-study` regenerated 380 tapes with ordered quads enabled. The
`regress-6P1iNh` screen exposed missing promoted payloads, an interrupted
clear miscount and eleven false negatives from requiring positive tape
cases for directed queue faults. Require the requested tape, nonzero
checks/cycles, positive cases outside `neg_*`, clean log and zero exit.
The original push failure reproduced on auto-PGO, `use124` and `origin`.

`fix1/suite` and `final-vg/suite` both passed the same 315 labels. After
the strict-elaboration and display fixes all PASS and PHASE records still
matched, including event order and cycle numbers. Final totals: 299 main
tapes, 14 negative/recovery arms and two small-geometry runs; 9,837 cases,
4,369,290 checks and 303,838,930 simulated cycles. The separate immediate
copy replay passed 1,641 checks in 874,710 cycles. Assertions on, burst
on, ordered main model, observed split normal arm, dual WorkSink refusal
arm. Private builds, not production PGO or strict qualification receipts.
Checked 88 local RTL, bench, file list, waiver and runner hashes against
the final snapshot. `final-vg/suite/inputs` SHA-256
`001502dfa47bc1571816b0be5d8d744b21e8b4a0c59024a1d3206dbfe9c05ccd`
includes all three ELF identities and tape/expectation hashes.

`fix3/ctl0` caught the six-bit display reply wrap at word 64. Final
`check0` and `check1` each passed 42 cases and 434 checks. VgCtl Yosys
screens passed disabled/enabled (enabled 21,131 cells, 3,025 FF, no ABC).
VGSYS disabled synthesis passed. Enabled reduced geometry elaborated
with 243 warnings and no errors (`--no-proc`); the earlier enabled
`fix3` synthesis timed out at `PROC_PRUNE` after 1,800 s. No enabled
VGSYS synthesis, physical timing, scanout or conformance sign-off.

### Packed-field follow-up: separate native costs from DFG candidates

Proxy `runs/packed-study-ZXyFWm5V`, see Verilator performance guide section
67. `g6lc_sentinel_execution.py` now partitions selected x86 mnemonics by
sampled period, including unresolved and other DSOs in the denominator.
Historical triangle `instructions:u` (logic / shift / bit-test / selected
vector permutations, percent):

| ELF SHA prefix | Logic | Shift | Test | Permute |
|---|---:|---:|---:|---:|
| opt1 21b6cca28136 | 15.58 | 3.03 | 0.01 | 0.00 |
| opt2 d6e65cb49168 | 13.01 | 2.67 | 2.20 | 0.50 |
| cold 426037127331 | 12.41 | 2.87 | 0.90 | 0.63 |
| use124 fb9ca47f7656 | 13.08 | 3.03 | 5.44 | 2.16 |

Separate envelopes, not paired speedups. Opt1 `VlTriggerVec::BitRef`
assignment `andn` at 0x82c89f accounts for a large part of the apparent
logic gap (function's `andn` period 2.95% of event). On use124, register
file `tc_sram` includes a `vperm2i128` half swap at 0x76e48d between two
unaligned moves. The whole selected permutation group is 3.41/3.57% of
triangle/copy `cycles:u` (`cycles.json`); no basis to assign it all to
that expression or infer an RTL layout. Measure copies and address
generation together before optimizing the shuffle.

With `--prefix Vtb_g6lc_apu_vgsys --plugin apu_vgsys_perf.lua --dfg-plan`,
`apu-sentinel-qlaqua/dfg` (84 dumps) selects no extra flags. Four pre-inline
bit concatenations are not byte planes. One post-inline direct strided
family reads four 16-bit fields from `rec_q` at offsets 32,64,96,128.
No automatic suppression or fixture change. Lua now screens concrete
lane shapes separately instead of requesting all three packing passes.

Positive control: `g6lc_sentinel_fixture.sv`, scratch `serial-bin`, one
pre-inline packed byte plane. Extracted generated RHSs in `plane.cpp`,
GCC 13.3 `-O3 -march=native`: 38 vs 9 static instructions including
entry/return. Both matched an independent bit loop on 256 possible plane
values with randomized background bits plus 100000 random words. This
is local code reduction, not whole-model performance or full equivalence.
45 remote tests passed, one/two-thread observer C++ and headers identical.

### 2026-12-13 - Carry walkback and partial-product folding

Retired experiment. The pass and policy hooks were reverted: the measured
whole-workload exposure was too small. The artifacts below are historical.

Proxy `runs/carry-ba849DUX`, scratch `fold-bin` SHA-256
`9d51f410fc1eb67c85e4aa3f4d0b7a3047c1725c6df1d32d78133c1405630df2`.
Used the earlier `mc-apu-Wl8hwi/origin` receipt and historical SV closure,
not a new performance run of the repaired Venus tree. Flag-off C++ and
headers matched historical emission after stripping origin comments.

`tri-walk.json` / `copy-walk.json`: double shifts at 0x5f6031 and
0x4a8563 map via replay DWARF to packed response merges. Optimized root
vertices 7205 and 7310 are 64-bit CONDs at `g6lc_apu_apmem.sv:674`.
Slot offsets move by two bits per 66-bit response; adjacent lane control
bits and data share words. This is co-emission, not exclusive ownership.
Investigate forwarding a slice of a packed concatenation to its original
producer before repacking, preserving response priority and status bits.
Do not treat the unrelated rounding ADD 503 as a shift/add product.

The first arithmetic matcher rejected shared outputs and found zero
products. Allowing all uses of the root to move together while retaining
the internal sharing guard yielded two pre-inline folds, zero post-inline.
The pre/post observations are not four rewrites. `plan.json` also requests
the independent empty-mask experiment; only the product flag was tested.

| Generated RHS / historical SV | Inputs | GCC 16.2 static insns before -> after |
|---|---|---:|
| `wg_xy_prod_w`, `g6lc_apu_shmod.sv:1311` | crow bits 8:0 and 40:32 | 55 -> 6 |
| `ent_xy_w`, `g6lc_apu_shwave.sv:4735` | entry bits 39:32 and 47:40 | 45 -> 5 |

`rhs.cpp` substitutes a row pointer for the generated member path. Isolated
noinline `-O3 -march=native` functions including return matched an unsigned
reference for every 9x9 and 8x8 pair with dirty surrounding bits. Matched
control DWARF assignment lines cover 29000087/115798347394 triangle and
58000174/107668323004 copy instruction period (0.025/0.054%). Not a
whole-model speedup. The generated root header changed, so old objects
must not be mixed. No linked candidate replay or production promotion.
46 remote unit tests passed; compiler fixture checked positive planning,
wrong bit, padding, data and false arm mutations, plus unchanged observer
emission with one and two threads. No RTL or hardware interface change.

### 2026-12-13 - Repaired VGSYS: packed writer and arithmetic walkback

Proxy `runs/mc-apu-Wl8hwi/walk-5M1e38Nj`. Rechecked 83 RTL, bench,
waiver and file-list hashes against `final-vg/src`. Cold, asserted,
observed split fixture, ordered quads and MP bursts on. This is not the
earlier `origin` RTL. Compiler `2dbdad313fc4decc...` regenerated 89
optimized snapshots. The 149 generated C++/headers matched the retained
control after stripping lineage comments. Relinked `control` with build ID
`92c99cdf8ce3078a50e99154f027a3c2047a79b6`; original, control and `base/debug`
shared `.text` SHA-256 `dbd8b60e72cc2838581af439361cbe470f5e40e22eb0c53224c05e76fabacee2`.
`ctrl.db`, `cand.db`, `base.sha`, `candidate.sha`, `ranks/`, `families/`
and `recheck/` retain the objdump, capture and DWARF joins. Percentages
below divide self period by the entire event, not only mapped samples.

**Rejected flag.** The previous policy saw a single REDOR over AND
and requested `guard-empty-mask`. The actual compiler inserted zero
guards before and after inlining; all 149 files were byte-identical.
Require an ordered, private bank of masked reductions sharing the same
full-width mask. Keep the isolated reduction visible as a probe. The
updated `--dfg-plan` requests no second-build flags on this image.

**Packed transport.** `bank_context` groups nonoverlapping packed drivers
by snapshot, destination and width, retaining per-site operation, SV
location and bit offset. Of 19 candidate groups, the largest was the
64-bit response mux at `g6lc_apu_apmem.sv:674`, offsets 1,67,133,199,...
in 66-bit records. This is a rotating alignment problem across EData
words, not arithmetic carry. Direct forwarding to aligned consumers would
still have to preserve status, priority, intervening stores and all other
observers. Control instruction context 0.762/0.914% (triangle/copy);
all groups together 0.598/0.681% of cycle samples. Not a large-gain path.

**Arithmetic carry.** The `shared_addends` probe found the same two
32-bit terms in `X+(A+Y)` and `X+(B+Y)` in `pa_fdsu_srt_single.v:789-794`.
Snapshot 112 pairs 796/795 and 798/797 share vertices 1080 (shifted
remainder) and 1084 (sign correction). Factoring `X+Y` would save one
scalar add only under equal-width modular arithmetic without shared
intermediates. Candidate IP 0x562d4c is actually a `vmovq` loading two
adjacent operands; 0x562d70 is `vpaddd`. GCC already pairs these lanes.
Changing the sample period from 1,000,003 to 1,548,587 changed triangle
context from 0.273 to 1.534% on the *same* control and 1.657 to 1.627%
on the candidate. Do not infer a slowdown or a fusion win from this line.

**Working discriminator.** FPnew `fpnew_pkg.sv:348` and
`fpnew_cast_multi.sv:267,309,465-469` use integer powers of two for bias
and exponent limits. The `AstPow` shift rule does not catch `AstPowSU`.
The emitted `VL_POWSS_III` reaches the general repeated-squaring loop;
`verilated_funcs.h:1256,1258` alone carried 7.41/8.02% of sampled
instructions. The isolated `apu_pow2.lua` overlay replaced 80 sites in
four TUs (40 fast). It keeps argument evaluation, guards counts >=32
and leaves result truncation to the caller. No general floating-point
rewrite. Runtime differential: 786,432 width/signedness/exponent cases
with UBSan, including negative and excessive counts. 46 remote tests passed.

Across 24 non-PGO ABBA/BAAB executions of triangle, immediate copy and
`ue_gpos_fsubocopy_1`, instructions/sim cycle fell 8.17-8.19% (~123,100
to ~113,030). Wall ratios spanned 0.755-1.206 under competing work;
no throughput claim. Profiling runs were separate, with identical stdout.
Cast self instruction share fell from 12.29/12.37% to 4.81/4.81%.
Root NBA sequential, FMA and SRAM still represented 54.32/12.74/8.71%
of candidate triangle cycle samples. These are disjoint self weights,
not removable fractions.

### Four-job broad PGO/LTO replication on held-out tapes

Same experiment root, `pgo/`. Both private arms started with identical
`final-vg/split` generated inputs, GCC 16.2 native, assertion hoisting
(506 each), `-DVL_SIMD_PREFER_512 -fno-semantic-interposition`, stable
per-arm object paths, no ccache. `apu_pgo_cost.build` trained on immediate
copy then triangle, matching event hashes. Each rebuilt 131 objects with
128 nonempty profiles and one missing-profile warning for the same VN
package TU. Four cast source files and their make rules differed between
overlays. B appended `apu_pow2.lua` to the standard policy. The later
shared-addends observation is not a transformation. ELF SHA-256:

- A `44fde40d6fed81c69060d5329412af17e93aeeb1d2952c560189a7a93db5f5f3`
- B `0fd13f0686f662d0e2948b7c0ca9834290d45d65629619cd7537ee954e484226`

`apu_replay_pair.py`, CPU 3, 24 cold runs, four per image and tape.
Medians per image; last columns compare throughput within each order.
All work records matched across both orders, max ULP zero.

| Holdout | Sim cycles | Checks | A -> B cycles/s | A -> B insns/sim cycle | ABBA | BAAB |
|---|---:|---:|---:|---:|---:|---:|
| ue_gpos_fsubocopy_1 | 947096 | 17252 | 127945 -> 137290 | 114322 -> 106245 | 1.073 | 1.069 |
| ue_cpos_i2i_blit_1 | 875266 | 4594 | 129191 -> 137856 | 114292 -> 106218 | 1.063 | 1.071 |
| ue_cpos_xfer_big_1 | 1530724 | 1942 | 127223 -> 137478 | 114666 -> 106591 | 1.081 | 1.074 |

Separate build-ID-bound `perf record` captures, period 1548587, 20
windows, byte-identical stdout. `apu_execution_families.lua` grouped
native entry aliases once; no debug-line transfer from the non-PGO
image. Cast instruction share fell 11.06 -> 4.18% on graphics and
11.05 -> 4.16% on long transfer. B cycle shares (graphics/transfer):
root NBA sequential 44.86/45.58%, FMA 15.90/15.98%, SRAM 9.25/9.59%.
Combined 70.01/71.15%; their instruction shares sum to 68.01/68.39%.
Even after this gain, doubling A requires removing about 46-47% of B
time net of guards, or roughly two thirds of those three families if
all savings came from them. Reaching 30% of A instructions would
require eliminating nearly their entire combined instruction weight.

Next discriminator: measure producer changes and read-before-write sets
for the mixed root groups feeding FMA normalization (`fpnew_fma.sv:551`)
and the SRAM return fan-out (`g6lc_apu_shwave.sv:2717-2725`). Keep
reset, state transitions, assertions and memory writes unconditional.
No activity skip, default promotion, RTL timing or ISA change. Require
independent builds, full regression and clean profile receipts first.

### Consumer demand and routing study (offline)

`walk-5M1e38Nj/demand3` re-ranked the retained non-PGO control and pow2
images, triangle and immediate copy, both events. All eight reports
preserved every old ranking and conserved mapped sample period separately
for demand, direct routes and immediate neighbors. 50 remote tests passed.

Across 89 snapshots, 14,962 supported combinational vertices, no whole
32-bit output word dropped after reader union, arithmetic prefix expansion
and full storage barriers. Subword contexts cover 0.317-0.379% of all
instruction period. The routing walk grouped 809 trees: 794 mixed-source,
six gathers, one regular stride and eight broadcasts. The 1,349 marked
assignments contain no SEL/CONCAT origins; zero direct attribution is a
coverage gap. Mixed-source neighbors accounted for 1.43-2.90% of sampled
instructions and 1.11-1.74% of cycles, not removable work. Examples are
the SRT remainder construction and the nine-word extension comparison
at `g6lc_apu_shmod.sv:1373`. Do not sum these overlapping screens.
No simulator rewrite or speed claim. Next discriminate by preserving
routing origins through emission and proving producer epochs, not by
assuming a storage driver can replace a read.

### Level-2 routing and dynamic-window lineage

Proxy `mc-apu-Wl8hwi/routes-cZlYEjYx/windows`, scratch compiler SHA-256
`15f2cd3ba71beae50aad0d696f5f96cbc37c7069897813c748c04dc397b67cba`.
Rebuilt the conversion, optimizer and emitter objects against the retained
compiler build, using the original walk's optimizer source. This is not a
full current-fork rebuild. Level 2 records the DFG opcode before AST
conversion (MUX also becomes AstSel). V3Expand replaces fixed routes
with other operations, so the previous exact-type screen missed them.
After stripping observation comments all 149 generated units matched.
The new debug image has the same `.text` address, size and bytes as the
non-PGO walk control. Reused its build-ID-checked samples and two periods,
not the PGO image. 53 remote tests and both thread fixtures passed.

4,621 assignments carried inherited routing markers (2,693 unique
snapshot/vertex references); 1,242 carried window markers. Each view
conserves mapped period separately. Percentages of the full event:

| Workload/event | Added fixed context | Also original | Dynamic right | Dynamic left | Dynamic MUX |
|---|---:|---:|---:|---:|---:|
| Triangle instructions | 10.385 | 4.582 | 2.696 | 0.446 | 0.591 |
| Copy instructions | 9.905 | 5.462 | 4.326 | 1.081 | 0.475 |
| Triangle cycles | 9.595 | 4.380 | 1.824 | 0.164 | 0.458 |
| Copy cycles | 8.955 | 4.632 | 2.756 | 0.530 | 0.411 |

Windows overlap the first two columns. Of 188 wide dynamic sites, 164
are MUX and only 12 each are left and right shifts. Count is not cost.
Changing triangle instruction sampling period from 1,000,003 to 1,548,587
gave 10.258% added fixed context but 5.560% right-shift context. These
are inherited line locations, not speed estimates or exact shift costs.

Snapshot 116: CONCAT 286 -> constant SHIFTL 287 -> dynamic SHIFTR 288
with offset 236 corresponds to `fpnew_fma.sv:363`. A sampled `mov` at
0x571564 maps to the post-helper word copy, not the shift itself. All
100 output bits are needed. Candidate: carry a narrow payload and its
alignment to the requested words and sticky reduction, not a blanket
shift-helper replacement. Require compiler-proven literal padding, bounds,
sticky/rounding equivalence and complete read/write coverage. No Lua
lowering or throughput claim; avoid inferring literal values from CONST
vertices in snapshots that omit them.

### Aligned payload lowering: keep opt-in

`mc-apu-Wl8hwi/align-Y0FI5OhW`, incremental compiler SHA-256
`3a8cc6a8a34556677693dece4f82394f87c9bdbfefbaed36b5c96fa085385484`.
`-fdfg-peephole-align-payload` replaces a private, zero-extended payload
shifted left by a nontruncating constant then logically right by a dynamic
count. Scope: 65-128 output bits, payload <=32, count <=16, acyclic
two-state DFG only. For each output word starting at b, form unsigned
`i = amount + b + 32 - position`. Select the low result bits of
`(uint64(payload) << 32) >> (i & 63)` only if i < 64, otherwise zero.
The count bound prevents overflow into the valid range; negative indices
wrap above it. All result bits remain available to sticky and data readers.

`test_g6lc_align_payload.py`: five widths, 256 inputs x 258 counts each,
both modes matched bit oracle and sticky checks. Wrong position detected;
padding, truncation, oversized payload/count and sharing shapes rejected.
Both thread fixtures passed. Disabled generated C++/headers identical
to previous 149 units. Enabled: 0 pre/2 post-inline roots, 19 changed
units, 66 -> 0 generated `VL_SHIFTR_WWI(100,...)` calls. Observer-free
emissions matched both marked arms after stripping comments. Non-PGO
triangle/copy: 16 passing cold runs, 0.55-0.57% fewer instructions;
concurrent builds, no timing inference.

Fresh PGO/LTO arms: same prior combined pow2 policy (80 sites and
506 assertion guard hoists each), 131 objects, 128 profiles and same
VN package missing-profile warning. A reproduced the previous pow2 B
SHA-256 `0fd13f0686f662d0e2948b7c0ca9834290d45d65629619cd7537ee954e484226`.
B `31435afadb6a1e9c8f87bd7537b851cfa9624c107717252263207b9f5b01294e`.
Trained on immediate copy and triangle. 16 cold holdout runs passed:

| Holdout | Cycles/checks | Instructions/sim cycle A -> B | ABBA throughput B/A | BAAB |
|---|---:|---:|---:|---:|
| ue_cpos_vec4arith_1 | 856037/1450 | 106356 -> 105481 | 1.038 | 1.049 |
| ue_gpos_fsubocopy_1 | 947096/17252 | 106247 -> 105436-105439 | 1.022 | 0.928 |

Separate build-ID-bound profiles matched stdout, max ULP zero. FMA
instruction share fell 18.15 -> 16.79% and 18.04 -> 16.65%. Across
143 FMA symbols per image, static `mov` count fell 15088 -> 13663,
while `cmp` rose 1371 -> 1486. Text 4873225 -> 4854932 bytes.
Measured whole-model instruction savings only 0.76-0.82%, inconsistent
graphics timing. No Lua default. Prioritize grouped producer/consumer
work over further isolated shift rewrites.

### Runtime LLVM ORC and memoized priority evaluation

Remote `mc-apu-Wl8hwi/jit-WrZTXpnk`. Scratch non-PGO replay only,
`routes-cZlYEjYx/windows/model` SHA-256
`8a6f1572d1c2fe0ab91d80a9053d7706293af09e29d3b08cd3f8acfffa8d806c`.
Relinking the retained objects reproduced the baseline byte for byte.
Normalized the same reviewed 51-bit leading-zero function at 34 sites
and compiled it to LLVM 18 bitcode with Clang offline. Bitcode SHA-256
`cff97f316f2f45844d2f6d7c7c35e67d7dbd23d97286c4f7a37f3c06389fe4eb`.
ORC compiles the embedded bitcode once per process. Memoization uses
the full two input words, valid bit and both outputs per site/thread;
hits still assign count and empty. No event suppression.

Shadow compared the native body, actual JIT call and cached result on
every evaluation. Vector arithmetic: 29,104,524 hits / 29,105,326 calls.
Fragment copy: 32,192,739 / 32,201,332. A missing key comparison failed
both workloads as required. `measured` has two mirrored cold runs per
arm per workload, pinned CPU 3. All 24 matched shadow stdout with max
ULP zero (33/1450/856037 and 27/17252/947096 cases/checks/cycles).
`checked` added the stale mutant and relink guard; measured arm native
text and bitcode were identical on rebuild. Mean instructions/sim cycle:

| Arm | Vector arithmetic | Fragment copy |
|---|---:|---:|
| Original GCC | 123140 | 123073 |
| GCC inline + memo | 122115 | 122058 |
| LLVM AOT | 123824 | 123762 |
| LLVM AOT + memo | 122221 | 122160 |
| LLVM ORC | 123811 | 123728 |
| LLVM ORC + memo | 122305 | 122232 |

ORC initialization through first symbol lookup took 6.69-10.27 ms
(median 8.53 ms, excludes offline frontend and dynamic loader).
JIT+memo removed 0.68% of instructions vs original, inline memo alone
0.83%. Cold aggregate JIT+memo wall ratios 1.229/1.109 are not robust:
the graphics baseline alone varied 44,717-74,434 sim cycles/s.
No steady-state speedup established. Earlier PGO profiles placed only
1.24-1.55% of sampled cycles in named LZC functions; not all are
removable, and inlined sites are outside that screen. No default change.

Related `scan-a041LC0s`: aggressive priority scan over scattered bits
raised instructions ~2.1% despite 34 native LZCNT sites. Final opt-in
pass requires descending contiguous packed slices; no matches on this
model. Exhaustive 16-bit and 62-key boundary fixture passed, as did
guard/code/scatter rejection and 149-unit disabled output identity.

### Memoized FPnew FMA arithmetic regions

Proxy `mc-apu-Wl8hwi/fmajit-VpEdBz7G`, same retained non-PGO model
and byte-identical native relink as the LZC study. Final results only:
`checked-pair` (full fields) and `compact-pair` (projected key + fused
alignment + recursive LLVM extraction). `arms` is rejected: fresh
kernel execution diverged because a partial write inherited bit 76.
Both final kernels explicitly include that input, always run the three
scheduled pipeline assignments and restore 19 scalar/word destinations.
Normalized arithmetic body SHA-256
`aed1e1789253d39c47202c32b0187d9a4b6f46ed6e338740e3097472272b4a0e`.
32 sites, one shared kernel and one last-value entry per site/thread.

The compact comparison uses 96 operand bits, 24 classification bits,
four operation bits, modifier, RDN predicate and product carry. No hash.
The reviewed 100-bit alignment becomes a 24-bit payload placed at bit
76 in unsigned 128-bit arithmetic, right shifted by a seven-bit count.
Bitcode fell from 38,876 to 12,892 bytes. Median ORC setup/lookup over
eight cold JIT launches per design fell from 96.57 to 39.63 ms. The
offline frontend and loader are not part of this setup measurement.

Both variants passed 524,288 directed/deterministic randomized checks
each, including destination clobbers, control projection and missing
carry-key mutation detection. Both detected the frozen-cache mutant
on vector arithmetic (27,393,216 calls, 1,696 full vs 800 compact
misses). Fragment copy had constant FMA results (30,307,104 calls,
64 vs 32 misses). The frozen mutant survived there; report idle
overhead only. Both shadow modes compared fresh JIT, cached and
original outputs per call. Original LZC shadow/mutant regression passed.

48 cold mirrored executions matched original stdout, checks, cycles and
max ULP zero. Mean retired host instructions per simulated cycle:

| Arm | Full vector | Full graphics | Compact vector | Compact graphics |
|---|---:|---:|---:|---:|
| Native | 123140 | 123081 | 123140 | 123081 |
| Native memo | 117636 | 117625 | 118123 | 118095 |
| ORC | 128071 | 127914 | 125674 | 125609 |
| ORC memo | 118740 | 118634 | 118627 | 118572 |
| LLVM AOT | 127245 | 127153 | 125169 | 125133 |
| LLVM AOT memo | 117994 | 117974 | 118314 | 118289 |

Compact ORC memo saved 3.66-3.67% vs native; full inline memo saved
4.43-4.47%. Full vs compact ORC memo aggregate wall ratios against
their own controls were 1.294/1.371 vs 1.027/1.070. Shared-host timing
and only two samples per arm preclude a throughput claim. No PGO or
default change. Do not sum with LZC results. Next compare inline reuse
against ORC on high-churn operands before adding more kernels.

### Producer-owned FMA results

Remote `mc-apu-Wl8hwi/owned-jn5EbqWq/measured`, same non-PGO replay,
single simulation thread. The generated source receipt SHA-256 is
`798b9bcafa3f0df458f9579b35a4b980a971c335f045bdf529e6dbe160eb687c`.
Resident ORC executable SHA-256
`de5317655483c453c91406898501a2b01bc519fb080f7b12504357c900d1018b`;
same bitcode as compact restore. Audit found 32 regular writers, 32
settle writers, constructor reset and initial partial product write.
Do not transfer this ownership assumption to another image.

On pipeline holds the original low operand/control fields are unchanged.
Keep both scheduled prefixes. Guard classification and arithmetic
separately with per-lane owner/validity, invalidating on pre-update
transfer valid, reset, object change and cold writes. No key or output
copy on hits. Native and JIT both passed 131,072 randomized paired
steps each (28 destinations after each stage, including frequent
transfers); a missing cold invalidation failed both. This is a
functional stress test, not a high-churn throughput measurement.

Four cold arms in mirrored order, CPU 3, 16/16 stdout matches with
the prior control, zero max ULP and unchanged checks/cycles. Mean
instructions per simulated cycle:

| Arm | Vector arithmetic | Fragment copy |
|---|---:|---:|
| Original | 123140 | 123073 |
| Compact ORC with restoration | 118624 | 118569 |
| Resident ORC | 108613 | 108557 |
| Resident native | 108490 | 108459 |

Shadow checked resident outputs against fresh ORC and original results;
992 misses / 27,393,216 vector calls, 224 / 30,307,104 graphics calls.
Bypassing producer invalidation failed vector; graphics remained an
idle control. More misses than compact memo are expected on identical
transfers and resets. Resident ORC retired 11.80% fewer instructions
vs original and 8.44% fewer vs restore (includes skipping repeated
classification). Wall ratios vs original were 1.090/1.188, host-cycle
ratios 1.092/1.167. Native retired slightly fewer instructions but wall
ratios were 0.968/0.858. Two samples per arm on a shared host do not
establish throughput; no matched PGO or general scheduler qualification.

### Compiler-derived receiver and writer screen

`mc-apu-Wl8hwi/owners-eRUshySs` on the proxy. Private incremental
compiler `final` SHA-256
`fd6458fefa209cc36373347a87439df11b90fe97c3c219ed8e99721ef4e5d4de`
uses the retained compiler objects and a rebuilt C++ emitter. Not a full
fork build. `--dumpi-sentinelowners 1` records final AST declaration IDs,
direct receivers, calls, access kinds, fixed word selectors and direct
constant AND masks. Two independent runs produced the same ~111 MiB TSV
(`51bc0f9edc616d5d7968515e03c01bb5e004a7b293c1050ef2bbe9275374b0fd`).
All 149 generated C++/header units matched the retained control.

603 functions, 13 with multiple call receivers. 258 single-receiver NBA
functions with member writes; 105 had one observed peer producer and no
unresolved writer (64 FMA, 16 cast, 16 noncomp, 9 divsqrt). This counts
functions, not independent regions. All 258 had cold writer obligations;
114 shared stores and 169 had potential partial updates. Counts overlap.
Interprocedural aliases, branch coverage and scheduling dominance are
not proved. No automatic whole-function skips.

For the pinned FMA closure the compiler edges recovered 32 pairs and
34 cold invalidators. Each arithmetic function shares three control
stores with its producer and reads product word 2 under 0x1000 (bit 76).
The audited boundary and transfer/reset test remain mandatory. Native,
ORC, shadow and stale executables all matched `owned-jn5EbqWq` byte
for byte. Both resident arms passed 131,072 paired steps and the cold
invalidation mutation again. The prior replay measurements therefore
apply to the same binaries; no new throughput result or added savings.

### Combined resident cast, noncomp and FMA

Proxy `mc-apu-Wl8hwi/fpgroup-vuqemcaj` (`measured`, `active` comparison,
`math` math450). Same pinned non-PGO model, compiler ownership dump and
single-thread FMA bitcode. Combined ORC image SHA-256
`46b6d37f63e1948e566c6b68dda473cca92298a5a9ecc19221717b9033b833ff`.
The new cast and noncomp regions are native, not additional ORC kernels.
Compiler receiver edges identify eight pairs each and 11/10 cold writers.
Preserve transfer/reset updates, the noncomp min/max assertion and native
dynamic format indexing. Only reuse the reviewed suffixes on holds.
Shadow checks 8/20 cast and 5/1 noncomp destinations after their respective
producer/consumer stages. Separate randomized paired-method tests passed
131,072 steps per family and caught cold and valid-transfer mutants.

32 cold runs, four arms in mirrored order on CPU 3. Mean host instructions
per simulated cycle; final two columns are original/combined ORC host-cycle
and elapsed-time ratios (larger is faster).

| Session | Original | FMA ORC | Combined ORC | Combined native | Host | Wall |
|---|---:|---:|---:|---:|---:|---:|
| ue_cpos_vec4arith_1 | 123140 | 108612 | 92229 | 92106 | 1.206 | 1.202 |
| ue_gpos_fsubocopy_1 | 123074 | 108557 | 92187 | 92100 | 0.906 | 0.902 |
| ue_cpos_compare_1 | 123050 | 108545 | 92180 | 92060 | 1.173 | 1.170 |
| ue_cpos_math450_1 | 123160 | 108614 | 92242 | 92141 | 1.395 | 1.396 |

All four arms matched original stdout per vector. The initial math450
control failed the runner's zero-only assumption, not the bench: its
G2f limit is two ULP. Reran the complete math comparison requiring exactly
`ulp1=9 ulp2=0 maxulp=1`, 5,567 checks, 918,430 cycles. The other three
histograms remained zero. The aborted control is excluded.

Cast/noncomp misses per stage were 56/56, 59/56, 312/248 and 824/760
respectively, including resets. Even math450 had only 824 cast misses in
7,347,448 visits. Combined ORC saved 25.09-25.10% of instructions against
original and 15.07-15.09% against FMA-only. Native retired slightly fewer.
These are aggregate savings on sparse workloads, not a benefit attributable
to ORC. Graphics elapsed throughput regressed; shared-host two-sample
results do not qualify a production policy. Repeat with matched private
PGO and sustained transfers before broader integration.

### Grouped scheduled dispatch and divider fixed points

Proxy `mc-apu-Wl8hwi/groups-1nsvoY7y`. Retained single-thread non-PGO
model, CPU 3, identical FMA bitcode. `arms` (`fp-groups`) groups 152
call sites: 48 producers, 40 FMA/cast consumers, 32 LZC and 32 rounding.
The eight noncomp consumers still execute their assertion path. Mandatory
valid and pipeline input stores stay at their original scheduled positions.
`wide` (`fp-groups-dsq`) adds 18 combinational calls under a separate
trigger, not the divider iteration/state updates. Their nine receivers
use exact comparison over 95 fields, including 45 destinations; only a
previously unchanged pair with matching current state can be skipped.
Neither variant groups SRAM or moves work across another call.

Two mirrored four-arm batches, two runs per arm per workload. First
(`measured`, `active`) grouped ORC versus per-lane resident ORC saved
8.13-8.19% instructions. Second (`dsq-default`, `dsq-active`) added the
divider, saving another 3.35-3.36% versus grouped ORC. Table uses only
the second batch, instructions per simulated cycle and original/wide ORC
host-cycle and elapsed ratios including initialization.

| Session | Original | Groups ORC | Wide ORC | Wide native | Host | Wall |
|---|---:|---:|---:|---:|---:|---:|
| ue_cpos_vec4arith_1 | 123140 | 84699 | 81857 | 81539 | 1.722 | 1.714 |
| ue_gpos_fsubocopy_1 | 123078 | 84699 | 81863 | 81567 | 1.736 | 1.728 |
| ue_cpos_compare_1 | 123050 | 84681 | 81833 | 81526 | 1.755 | 1.748 |
| ue_cpos_math450_1 | 123160 | 84693 | 81850 | 81565 | 1.723 | 1.716 |

All 64 timed stdout hashes matched per workload, including the reference
Math450 histogram (nine one-ULP differences; others zero). Shadow mask
counts agreed with per-lane misses. Math450 had 144 mixed FMA groups,
1,472 mixed divider groups and 10,866 active divider pairs in 918,431
group visits. Fragment copy had 4,638 mixed divider groups. The graphics
stale FMA mutant remains insensitive. The 8,192-step native stress runs
compared 39,321,600 bytes (groups) and 52,371,456 bytes (wide) to the
original archive; losing lane 31, cold invalidation or divider comparison
changed the output, and a split schedule was rejected.

Wide ORC `f53a52767a4fe8f04cde524712a8e2410ef35662a24212007ebdea5d6a29e291`
has 6,217,758 text bytes and 37,468 BSS bytes vs 6,177,339 and 35,644
for per-lane ORC. Its 33.49-33.54% reduction vs original is not a JIT-only
gain (native: 33.73-33.78%). Sparse activity and shared-host variability
limit wall-time conclusions. No PGO/LTO or general scheduler qualification.

### Unclassified read-only RHS: negative performance result

Proxy `mc-apu-Wl8hwi/autoexpr-3kotP0OC`, private incremental compiler
`readexpr` SHA-256 `a2155df8de7362ab1386bb843d2cf842cfbe382dd6473e443b5dcfc2fff9c8ad`.
Level 2 of `sentinelepoch` adds scalar multiplication and word selection
from wide packed members or statement temporaries. Removing the comments
reproduced all 149 C++/header units. The driver verifies this receipt,
resolves typed operands, shares identical normalized RHS functions and
checks LLVM read-only memory attributes. No ownership-based store skips.

1,371 root NBA sites in eight units, 100 distinct kernels (83 wide);
783 sites referenced local wide temporaries. Largest selected operation
count 181 including casts. Only 14 sites and 10 kernels ran across the
four probes. `all`/`measured` used full-domain lazy single-input tables
and direct ORC otherwise. Mean retired instructions/cycle 82,235 vs
81,852 for the grouped divsqrt ORC control (+0.47%). Mean ORC startup
68.54 vs 25.41 ms. Do not infer savings from static coverage.

`trained`/`eval` used only the vector-arithmetic shadow log, at least
1,024 visits per site. Four sites shared two 16-bit-input kernels using
256-entry fully tagged caches. LLVM folded the fifth site's 49-op RHS
to zero when the first two inputs equal zero; pass wide data by reference
and evaluate the original conditional expression in ORC on fallback.
The final driver uses tagged caches for both modes, not the initial
full-domain allocation. Trained executable SHA-256
`8728769e6b83639b256d81fe98285d6e64e105c3a62af828313943cd7d269cf9`.

| Session | Selected visits | ORC RHS evaluations | Control instr/cycle | Trained |
|---|---:|---:|---:|---:|
| ue_cpos_vec4arith_1 | 867001 | 23 | 81857 | 81878 |
| ue_gpos_fsubocopy_1 | 994154 | 20 | 81855 | 81874 |
| ue_cpos_compare_1 | 897044 | 43 | 81830 | 81861 |
| ue_cpos_math450_1 | 984172 | 42 | 81850 | 81872 |

Mean 81,871 vs 81,848 (+0.029%); ORC startup 30.48 vs 25.38 ms;
mean elapsed 7.73 vs 7.46 s, two mirrored samples per arm on a shared
host. No speedup established. All 32 timed outputs matched per vector
and eight shadow runs compared live results. Both 16-bit domains and
131,072 randomized wide steps passed; dropping a tag or guard input
was detected. Emitter neutrality fixtures passed with one/two threads;
4,096 level-1 edges matched and the missing-key mutant failed as expected.
Do not promote; look for hot groups with shared inputs, not isolated
long expressions dominated by cold paths or cheap native code.

### Multi-store scalar islands: fewer instructions, no throughput win

Proxy `mc-apu-Wl8hwi/islands-7RvME8xn`. Level-3 compiler SHA-256
`f81145b81649c66d8da62a3055214df90d5c2ba672cda5443dd86e0371d66282`.
Level 3 adds scalar locals. Comment removal reproduced all 149 generated
units; one/two-thread neutrality probes and level-1 4,096-edge mutation
test passed. The non-PGO grouped FP/divsqrt control was relinked exactly
(`f53a52767a4fe8f04cde524712a8e2410ef35662a24212007ebdea5d6a29e291`).

The scan required at least three consecutive assignments, 60 AST ops
including casts, 1-6 scalar inputs and at most 32 distinct outputs.
57 sites (608 assignments, 36 kernels) qualified, 32 ran during vector
arithmetic. Training on that session alone selected 25 sites with at
least 10,000 visits and under 10% misses. Those share 16 kernels, not
cache entries: 357 assignments, 262 final destinations, 10 sites with
input/output overlap. The shadow compares all final values before
continuing with original execution. Separate 131,072-step checks covered
the nine-result shift/add kernel, feedback, clobbers, missing-key and
missing-store mutations. This is not exhaustive coverage of every kernel.

`measured` had 16 initial timed executions. `matched` added AOT island
code from the same bitcode with identical callers, keeping FMA ORC in
all arms. All 40 timed stdout hashes matched per workload (including
the nine one-ULP Math450 results). Below: second batch only, CPU 3,
two mirrored samples per arm, instructions per simulated cycle.

| Session | Grouped | Island ORC | Island AOT | Visits | Misses |
|---|---:|---:|---:|---:|---:|
| ue_cpos_vec4arith_1 | 81853 | 80756 | 80433 | 18135658 | 148 |
| ue_gpos_fsubocopy_1 | 81867 | 80732 | 80435 | 20310282 | 3023 |
| ue_cpos_compare_1 | 81840 | 80738 | 80413 | 18541534 | 146 |
| ue_cpos_math450_1 | 81854 | 80729 | 80432 | 19567974 | 152 |

Mean instructions fell 1.36% ORC / 1.74% AOT vs grouped; host cycles
per simulated cycle rose 0.65% / 5.48%. Mean elapsed seconds including
startup: 7.133 grouped, 7.171 ORC, 7.513 AOT. ORC initialization was
25.03 / 50.26 / 24.96 ms respectively. Shared host, sparse activity;
do not promote or infer a throughput gain. Island bitcode SHA-256
`8593bd8cfed621fbb2e7a9aa0035d9a0a12abfa89832404ce1a5415f39be951c`;
ORC `0b4452f23f1c10d9f2a8a4afed0b56eea9c201d5e6ddcc59998c1dd2beb62f6e`;
AOT `3b44878d1c5c3d142044d75d4df4639d185a046f13aa99fd410366a0b522a8b4`.

### Development policy and projected island outputs

`mc-apu-Wl8hwi/liveouts-RwWOlXO2`: APU dev defaults to the standard Lua
policy plus `apu_pow2.lua` when exact specialization candidates exist.
`policy/{vgtop-lua,model-lua}` used the simulator PGO overlay preparation
path on private generated inputs. Lua 5.4 evaluated both files; the
companion digest `c01c45719b8cc967023b86e8c4614377f7d45b456929d15ea9575fe13e9e2bbb`
matched both requests and manifests. VGTOP/VGSYS: 80 power sites each,
473/506 assertion hoists. GCC 16.2 compiled all four affected objects
per model via overlay make rules. Not a new PGO training or throughput
measurement. The ownership-backed scratch builder separately reproduced
the previous grouped FP/divsqrt ORC executable byte-for-byte.

`slim/fast` SHA-256 `f227725a520b9174e3128044eb0d4beed91539f08919e59fbf8c059b6b060a08`
projects locals in 19 of 25 trained islands. Final aggregate fields
262 -> 85, normalized kernels 16 -> 18, static BSS 39,260 -> 38,332 B.
No model member or feedback input was elided. 131,072 product/feedback
steps passed and both mutations were detected. `matched`: CPU 3,
two mirrored cold samples per arm on each of the four previous workloads,
24 exact stdout matches plus four live shadows. Mean instructions/cycle
grouped / full / projected: 81,851 / 80,737 / 80,733. Host cycles/cycle:
41,883 / 42,021 / 41,936. Mean elapsed 7.424 / 7.437 / 7.431 s, with
substantial shared-host variation. No incremental throughput claim.
Keep projection opt-in. Next target is native hot-path attribution and
producer-side invalidation with explicit coverage of all writers.

### Producer-epoch divider, two-step SRAM sync, raster FMA and matched PGO/LTO

Proxy `mc-apu-Wl8hwi/maxspeed-WzSsMXk1`. Native `perf` sampling of the
`fp-groups-dsq` (`wide`) simulator found 9.49% of remaining retired
instructions in `tc_sram` (plus 3.32% of host cycles in unaligned AVX-512
`memmove`), 9.24% in `fpnew_divsqrt_th_32__pi13___nba_sequent` (plus
95-field per-lane `nba_comb` capture overhead in `___eval_nba`), and
1.93% in rasterizer `fpnew_fma__pi12` plus its two LZCs.

`g6lc_max_groups.py` (`--family fp-max`, now the default when `--owners`
is supplied to `g6lc_jit_lzc.py`) verifies from `--dumpi-sentinelowners 1`
and emitted C++ that zero non-constructor external writers touch any
member of `fpnew_divsqrt_th_32__pi13` (48 hot, 21 cold), `tc_sram__*`
(74 hot across 7 classes, 9 cold) or `fpnew_fma__pi12` (3 hot, 2 cold),
expanding scheduled coverage from 170 to 295 call sites (303 including
the 8 assertion-bearing noncomp consumers):

1. **Producer-epoch mutual fixed-point divider (`fpnew_divsqrt_th_32__pi13`,
   63 call sites across 9 receivers).** Replaces per-cycle 95-field
   `nba_comb` state captures with receiver slots `{seq_settled, comb_settled,
   d2_settled}` cleared by all 21 cold writers. `dsq __2` always runs its
   13-register sequential prefix and `VL_ONEHOT0_I` assertion, skipping
   its pure decode tail only when `d2_settled` and those 13 registers are
   unchanged; any prefix/tail write change or `dsq __3` write change clears
   `seq_settled` and `comb_settled`. `dsq __0/__1/__4` and `nba_comb __0/__1`
   run only when unsettled and require zero destination changes to settle.
2. **Two-step memory-version synced SRAM (`tc_sram__*`, 74 call sites in
   blocks of 2, 16 and 56).** Per-block 64-bit `dirty` masks start all-ones
   on cold invalidation or reset (`!rst`). Each NBA visit runs
   `run_mask = dirty | req_mask` and sets `dirty = req_mask`: an active
   read or write on cycle `T` forces one additional sync evaluation on
   cycle `T+1` (`rdata_q = sram[r_addr_q]; rdata_o = rdata_q`) before an
   idle bank can be skipped on cycle `T+2`.
3. **Rasterizer FMA (`fpnew_fma__pi12`, 6 call sites across 2 receivers
   and 2 LZCs).** Packs `(ops[0..2], op, mod, carry_bit76)` into 128-bit
   keys invalidated by `fpnew_fma__pi12` and `lzc__W33_M1` cold writers,
   guarding `__0`, `i_lzc__0` and `__1`.

`test_g6lc_max_groups.py` compared 21,266,432 bytes of recorded state
across 2,048 randomized multi-family steps (`2fdd64d6...` exact match),
rejected four split-schedule cases, and detected `lost-sram-sync`,
`lost-dsq-epoch`, `lost-rast-key` and `lost-cold` mutations. Post-change
`perf` sampling showed `tc_sram` reduced from 9.49% to 0.33% of
instructions, `divsqrt` from ~11.7% to 2.71%, and `fpnew_fma__pi12` to 0%.

**Matched non-PGO batch (`max-default`, `max-active`, 32 timed runs + 8
shadow/stale checks on CPU 3, two mirrored samples per arm):**
`arms/jitmemo` SHA-256 `64f58066047621f984bc09e6494b7cc6a5240324b71bdd79014665227d91d86e`
(6,203,828 text, 35,900 BSS); `arms/memo` SHA-256
`3628f6a90cea5725f3122e73c287a9e1bf40ef07d5dd52706bf8de89c0653a66`.

| Session | Original | Wide ORC | Max ORC | Max native | Host (ORC) | Wall (ORC) |
|---|---:|---:|---:|---:|---:|---:|
| ue_cpos_vec4arith_1 | 123141 | 81857 | 67999 | 67685 | 2.213x | 2.198x |
| ue_gpos_fsubocopy_1 | 123071 | 81859 | 68004 | 67722 | 2.218x | 2.204x |
| ue_cpos_compare_1 | 123050 | 81833 | 67989 | 67673 | 2.214x | 2.199x |
| ue_cpos_math450_1 | 123158 | 81847 | 68010 | 67724 | 2.210x | 2.195x |

**Matched PGO + LTO + Lua overlay qualification (`pgo-qual`, 40 timed
runs across five independent untrained holdouts on CPU 3):**
`g6lc_pgo_max.py` built `pgo_stock` (`13004ba89e8caaa3d174364a2ba3d825d3f10f4e82a2ecac86ed92af778c4ea5`,
4,927,783 text), `pgo_max_orc` (`22d1792ffcdcb5ddacd35784cd6540131a9394eca01fe430862ed4a0d5d444ce`,
4,869,354 text) and `pgo_max_native` (`90b66415fb459f159718259ea168101a53701583fec8c35f92d69882ac1b5989`,
4,901,003 text) with GCC 16.2 `-O3 -march=native -DVL_SIMD_PREFER_512
-fno-semantic-interposition -flto=auto`, `apu_vgsys_perf.lua` +
`apu_pow2.lua` (506 assertion hoists and 80 `pow2-i32` rewrites verified
in all three manifests), and 128 nonempty `.gcda` profiles each from the
disjoint training pair `ue_cpos_imm_copy_1` + `ue_gpos_tri_1` (build+train
time 240.91 s stock vs 211.63 s `pgo_max_native` and 207.91 s `pgo_max_orc`
at `-j6`). All 72 timed replays across both batches produced identical
per-workload stdout hashes and expected ULP histograms.

| Untrained holdout | Original | Stock PGO+LTO | Max PGO+LTO ORC | Max PGO+LTO native | Speedup vs PGO | Speedup vs orig | Native cyc/s |
|---|---:|---:|---:|---:|---:|---:|---:|
| ue_cpos_vec4arith_1 | 123140 | 106356 | 64925 | **64607** | **1.566x** | **2.947x** | 216,759 |
| ue_gpos_fsubocopy_1 | 123074 | 106253 | 64976 | **64688** | **1.571x** | **2.992x** | 218,691 |
| ue_cpos_compare_1 | 123049 | 106211 | 64909 | **64598** | **1.581x** | **2.997x** | 218,404 |
| ue_cpos_math450_1 | 123160 | 106455 | 64963 | **64663** | **1.590x** | **2.954x** | 217,104 |
| ue_cpos_xfer_big_1 | 122931 | 106591 | 65189 | **65011** | **1.565x** | **2.887x** | 217,148 |

`pgo_max_native` eliminates 39.01-39.26% of retired instructions beyond
the full `pgo_stock` (`apu_vgsys_perf.lua` + `apu_pow2.lua` + PGO + LTO)
baseline (47.12-47.53% vs original) and outperforms `pgo_max_orc` on every
holdout without ORC startup (~25-31 ms) or LLVM runtime dependencies.
Scope remains restricted to the receipt-checked single-thread VGSYS model
closure; compiler-native emission is required before enabling across
arbitrary moving RTL builds, and simulator speed does not establish
hardware timing closure or Vulkan conformance.

## 2026-12-14 - Compiler-native producer-epoch NBA skipping (`-fclock-skip-epoch`)

The `fp-max` mechanisms (producer-epoch mutual fixed-point settling,
two-step memory-version SRAM sync, resident operand hold) are now emitted
directly by the compiler in `V3ClkSkip::clkSkipEpochAll`
(`tools/verilator/src/V3ClkSkip.cpp:1973`), gated by the opt-in flag
`-fclock-skip-epoch` (`V3Options.cpp:1248`, default off). The pass runs
after `V3Trace` (`Verilator.cpp:489-491`) under `!lintOnly()` and refuses
only `mtasks()` models (stat `Clock skip epoch unsupported model
(mtasks)`); `--timing` does not block it, so the APU `--binary --timing`
flow receives full coverage. `collectEpochNbaSites` walks `_eval_nba`
trigger-ifs; candidate leaves require `callCount==1`, a non-top scope and
no arguments. Four spec families are recognized — TwoStepSeq,
PipeHold, ExtKeyedCascade and MutualFixedPoint — plus cold-path
invalidation at reset/initial/sequent writers.

**Regression evidence** (`test_regress/t/t_clock_skip_epoch.{pl,v}`,
plus `t_clock_skip_epoch_trace.{pl,v}` for `--trace` coexistence):
self-pass stats `groups=6 scopes=6 guarded calls=12 cold
invalidators=4` with all four families MATCH; generated
`__Vclkskip_ep_*` mask vars and per-stage guarded call blocks verified
in `Vt_clock_skip_epoch___024root__DepSet_*.cpp`. Four negative
mutations of the emitted guard code were all rejected by the sim
(`lost_sram_sync` FAIL cyc=26, `lost_sram_dirty` FAIL cyc=43,
`lost_pipe_reload` FAIL cyc=31, `lost_ext_recompute` FAIL cyc=31);
flag-off builds emit zero epoch artifacts.

**Real-design coverage** on `tb_g6lc_apu_vgsys` (`--binary --timing
--assert -Wall`, remote `ovh_calltorch`, dbg build
`--debugi-V3ClkSkip 4`): `groups=18 calls=283 scopes=131
invalidators=332`, 214 scoped `_nba_sequent__*` funcs, 27 emitted files
containing `__Vclkskip_ep_` masks — versus the hand-tuned `fp-max`
receipt's 295 targeted sites, now generalized to every provably safe
NBA scope.

**A/B correctness + speed on the real testbench.** Two `--binary`
builds from identical flags differing only in `-fclock-skip-epoch`
(control `vgsys_ct_bin`, epoch `vgsys_ep_bin`; epoch arm has 25 emitted
`.cpp` files with masks vs 0 for control). 13 sessions spanning compute
(`ue_cpos_*`), graphics (`ue_gpos_*`), transfer, negative/error paths
(`ue_cneg_*`, `neg_*`) and `epoch_reuse` produced **byte-identical
stdout** (all `PASS`, `checks=1450` on vec4arith) — the strongest
available same-binary-different-guard equivalence check.

| Session | Control s | Epoch s | Wall speedup |
|---|---:|---:|---:|
| ue_cpos_vec4arith_1 | 18.65 | 4.45 | 4.19x |
| ue_gpos_fsubocopy_1 | 15.20 | 4.90 | 3.10x |
| ue_cpos_compare_1 | 15.56 | 4.51 | 3.45x |
| ue_cpos_math450_1 | 14.33 | 4.47 | 3.21x |
| ue_cpos_xfer_big_1 | 19.88 | 8.61 | 2.31x |
| ue_cpos_imm_copy_1 | 11.47 | 4.49 | 2.55x |
| ue_gpos_tri_1 | 11.37 | 4.91 | 2.32x |
| ue_cneg_badmod_1 | 10.69 | 4.11 | 2.60x |
| ue_cneg_nopipe_1 | 9.48 | 4.14 | 2.29x |
| neg_reset | 10.30 | 4.26 | 2.42x |
| epoch_reuse | 9.43 | 3.97 | 2.38x |

(`neg_cursor` is a trivial 0.08 s startup-only session, excluded.)
Single-sample wall times; direction is uniform. Caveat: `ovh_calltorch`
is a shared host running unrelated ~15 GB `Variane_testharness` jobs
(~95 GB used), so absolute cyc/s is contention-depressed; the
instruction-count and byte-identity results are unaffected. `perf stat`
on
`ue_cpos_vec4arith_1` (724,855 simulated cycles) corroborates:
retired instructions 91.18G -> 46.35G (**49.2% fewer**, 125,745 ->
63,916 insns/sim-cycle — the same ~64-65k insns/cycle territory the
hand-tuned `fp-max`+PGO build reached, here without PGO/LTO), host
cycles 3.19x fewer, IPC 0.67 -> 1.10, branch-misses 12.7x fewer.
Epoch throughput on that session: 38.9k -> 162.9k simulated cyc/s.

**108-vector correctness sweep** (stratified `vn_vectors` sample on the
epoch binary): 56 clean `PASS`; 52 failures **all pre-existing and
behavior-identical to control** — 46 × `FAIL CK_PAGES got=58 exp=42`
(same deterministic signature on every `ue_gpos_*` vector; the gpos
scratch/page oracle was never regenerated for these tapes), 1 ×
`CK_REPLY`, 1 × `G`-class data mismatch, 3 × empty-fixture asserts and
1 × `$readmem` bounds — each class spot-verified **byte-identical**
against the control binary (`ue_gpos_interlock_1`,
`ue_probe_bufcopy_1`, `ue_sm5_core`, `ue_sm5_bindfull`, plus 11
CK_PAGES vectors). Zero epoch-attributable divergence.

**L4 bridge coverage.** `tb_g6lc_apu_bridge` (`g6lc_apu_sys` +
`ApuVenus`, the QEMU-socket fixture) verilates cleanly under
`-fclock-skip-epoch` after fixing a stale hierarchical probe
(`i_mem.gen_on.out_q` -> `i_mem.outstanding_o`; `g6lc_apu_apmem` has
`gen_off`/`gen_single`/`gen_slots`, never `gen_on` — pre-existing TB
bug, unrelated to the pass). Stats are identical to the vgsys probe
(18 groups / 131 scopes / 283 guarded calls / 332 cold invalidators,
20 mask files) because the bridge instantiates the same `i_vgsys`
subtree; emitted code shows the MutualFixedPoint mask
(`__Vclkskip_ep_mfp_srun21`) and per-lane divider snapshots
(`__Vclkskip_ep_s156..`) guarding `i_dsq` sequent calls inside the
Venus shader lanes — the exact `fp-max` target, now compiler-emitted.
Epoch stage cost: 0.864 s / 733 MB on the full SoC+Venus design.

**Overlap with `fp-max`:** mutually exclusive, not composable.
`g6lc_max_groups.py` parses *unguarded* contiguous call blocks in the
emitted C++ (`CALL.fullmatch` + exact `[18,9,9,9,18]` block layout); on
epoch-guarded emission the calls sit inside `if (!__Vclkskip_ep_..)`
blocks, so its structural checks raise `ValueError` rather than
double-guard. The epoch pass is the compiler-native generalization of
the same three mechanisms across all provably safe scopes; `fp-max`
remains the per-model oracle for cases the generic pass must reject
(`vlSymsp`/external effects, `public_flat_rw`, args, top-scope or
multi-call leaves). Whether `-fclock-skip-epoch` stacks with the Lua
policies (`apu_vgsys_perf.lua` assertion hoists, `apu_pow2.lua`
expression rewrites — both AST-level, orthogonal) and with PGO/LTO is
untested; simulator speed still does not establish hardware timing
closure or Vulkan conformance.
