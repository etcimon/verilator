# GSys LibreCore Verilator — simulation-performance engineering guide

This document is the consolidated performance reference for this Verilator
fork (pinned base **v5.008**, version string `5.008-g6lc-clkskip`). It
aggregates the fork's performance commits, the measured worklogs in this
tree (`apu-performance.md`, and the companion partition/threading analysis
kept beside the regression harness), and the runtime/emit mechanisms they
exercise. It is written to be **self-contained about this codebase**: every
mechanism below is anchored to a file, flag, or pass inside `tools/verilator`.
The large SoC/core designs these techniques were validated on are cited only
as *motivating examples* — the passes, flags, and runtime headers described
here are generic Verilator machinery.

> **Evidence discipline.** Every number quoted is a *measured* result on a
> specific model, host, and build. Wall-clock ratios on a shared host are
> directional only; **retired-instruction counts and byte-identical output
> are the trustworthy evidence.** See §8.6 for the measurement rules that
> make these numbers comparable.

---

## 0. Where simulation time actually goes

Before touching a pass, fix the mental model of what a Verilator model *is*:

- The front-end (V3Parse → V3LinkDot → … → V3Expand) lowers SystemVerilog to
  an `AstNetlist`. The optimization pipeline (`src/Verilator.cpp`) then runs a
  long sequence of `V3*` passes.
- `V3Sched::schedule` partitions the design into **evaluation regions** —
  primarily `_eval_act` (combinational/active) and `_eval_nba`
  (non-blocking-assign / sequential) — each guarded by a **trigger vector**
  (`VlTriggerVec`) that says which inputs/regs changed since last eval.
- `V3Clock::clockAll` converts sensitivity lists into `if (trigger)` guards
  inside those region functions.
- `V3Order`/`V3EmitC` emit the regions as C++ `CFunc`s, grouped into
  **MTasks** by `V3Partition` for `--threads N`.
- At runtime, `include/verilated*.h` provides the eval loop, the trigger
  vectors, the wide-word helpers, and (for MT) the worker pool.

**The dominant cost is almost never a single slow expression.** On the large
cores this fork targets, profile data consistently shows:

- ~100% of CPU inside the generated eval functions (`nba_sequent__*`,
  `nba_comb__*`, `eval_triggers_*`, worker `workerLoop`).
- Display/printf/file-I/O formatting ≈ **0.1%** — debug `$display` floods are
  a red herring; gating them changes nothing measurable.
- For multithreaded builds, the cost is frequently **synchronisation, not
  compute**: workers spin on the MTask dependency mask waiting on a
  ~2×-parallelism critical path (see §1).

So the levers fall into three buckets: **(a)** do less work per eval
(clock-skip, dirty/wake narrowing, DFG packing, wide-word SIMD); **(b)**
partition/evaluate more cheaply (thread count, trigger-word guards, split);
**(c)** compile the generated C++ better (PGO/LTO, `-march`, dead-init
elimination).

---

## 1. The evaluation / scheduling / partition model

### 1.1 Regions and triggers

`V3Sched` produces ordered statement lists per region. Each `AstAlways` /
sequent block becomes a trigger-guarded call. The trigger machinery is in
`include/verilated.h` (`VlTriggerVec`) and `src/V3Sched*.cpp`.

- **`-ftrigger-words`** (default ON at `-O1+`, `V3Options.h:409`): a region
  guard `at(a) | at(b) | …` over one trigger vector becomes **one
  `wordAny(word, mask)` per touched 64-bit word** instead of one `at()` per
  bit. On the reference OoO core this took 20,653 `at()` tests → 3,722
  `at()` + 2,565 `wordAny`, **−7.8% instructions/cycle**. Turn off with
  `-fno-trigger-words` only for A/B.
- `VlTriggerVec` is bit-packed (was `std::array<bool,N>`); `any`/`set`/
  `andNot` go through the word kernels (see §5). Commit `2321008fa`.
- `V3SenExprBuilder` computes wide **change-detect** previous-value copies
  (`__Vtrigrprev`) at module level, recomputed per trigger function and copied
  only on change (commit `20e9b4ae1`). `V3SchedAcyclic::fixCuts` narrows
  hybrid-loop sensitivity to the constant bit ranges actually read.

### 1.2 Partitioning into MTasks (`--threads N`)

`src/V3Partition.cpp` turns the scheduled logic into MTasks — the unit of
work a worker thread executes.

- **Cost model**: each vertex's cost comes from `V3InstrCount`
  (`src/V3InstrCount.cpp`). Edges carry dependency direction.
- **Coarsening cap**: `cpLimit = totalGraphCost*3 / (threads*5)`
  (~V3Partition.cpp:2780). `PartContraction` merges MTasks by a
  score-limited greedy pass to hit the cap. Auto cap is
  `50 * threads` MTasks unless `--threads-max-mtasks N` overrides.
- **`PartParallelismEst::parallelismFactor() = totalGraphCost /
  longestCpCost`** — reported as a stat only; it is **not** used to size the
  pool, and on these models it *overestimates* achievable parallelism
  (measured ~2× real vs predicted 3–7×) because the static cost model can't
  see post-packing critical paths.
- **Measured partitions** (reference OoO core): `threads=4` → 59 MTasks/149
  edges; `threads=2` → 29 MTasks/53 edges; `threads=1` → serial (no
  partition). **`--threads 2` was the measured optimum** — threads=4
  over-fragments and the sync tax exceeds the compute saved (see §1).

### 1.3 The synchronisation tax (why MT can be slower)

`include/verilated_threads.h` implements the worker pool:

- `VlWorkerThread::workerLoop` pulls `MTaskVertex`s from a
  `dequeWork<SpinWait>` and **spins** (`VL_LOCK_SPINS ≈ 50000`,
  `verilated.h`) waiting for upstream dependencies.
- `VlMTaskDoneMask` — a 16×u64 atomic done-bitmap (1024 tasks) with an
  even/odd set/clear protocol; `spinUntil` acquire-loads the dep words and
  `pause`s per iteration, `sched_yield` every ~50K spins.
- `VlMTaskVertex::waitUntilUpstreamDone` exists but is **dead code** on
  these models (zero calls) — the done-mask path is what runs.

**Measured**: on a ~2×-parallelism core, `threads=4` burned **~2.9×10¹²
retired instructions (≈56% of total) purely spinning** on the done-mask —
IPC dropped 0.49→0.17 and wall time *worsened* vs `threads=2`. The
critical-path thread is only ~19% busy; everyone else waits. **Match
`--threads` to measured parallelism, not to core count.**

**Reverted wait-primitive experiments** (all made it *worse*):
- cv-sleep `VlMTaskDoneMask` (`410921e33`, `SLEEP_AFTER_YIELDS=4` →
  `blockUntilReady`/`m_cv`): **+39% insns, +20–26% cycles** — waits are
  µs-scale and futex wake latency lands on the critical path. Reverted
  (`fee110c8d`).
- Adaptive futex block-wait (`8dfb42597`): **+50–62% insns**. Reverted
  (`350e57f24`).
- `V3Partition` coarsening cap at measured parallelism (`fd3f6b1be`):
  reverted (`f590db147`) — achievable parallelism is only known *after*
  packing, which needs a two-pass partition that was never built.

**Takeaway**: for sync-bound models, the win is *fewer* threads and *coarser*
MTasks, plus reducing per-eval work (§3–§7) — not fancier waiting.

### 1.4 `hier_block` / hierarchical Verilation

`--hierarchical` (`hier_block`) builds each instance as a separate model.
Measured on the reference core: build time 52→33 min and text 86.9→25.8 MB,
but **2.1× slower at runtime** — per-instance combo re-evals 2–3×/cycle plus
DPI port marshal plus a `rtc_time_i` input that changes every cycle.
Instance-partitioned scheduling is a missing V3Sched/V3Order feature. Kept
opt-in for build-time/footprint reasons only.

---

## 2. Pass pipeline — where the performance passes sit

`src/Verilator.cpp` `process()` runs (abridged, in order):

```
V3LinkDot/V3Param/... front-end
V3SplitPlan::splitPlanAll        (if -fsplit-plan)         ~L221
V3Soa::soaAll                    (if -fsoa)                ~L255
V3Wake::wakeAll                  (if -fwake)               ~L259
V3SplitPlan (again)              ~L263
... inline/const/gate/life/reloop/dedup/table ...
V3DfgOptimizer::optimize         (DFG peepholes + sentinel)  pre-inline & post-inline
V3Expand / V3Subst / V3Table / ...
V3Task (const-arg substitution)  commit 2d418315f
V3Premit / V3Const / V3Delayed   (NBA lowering)
V3Unroll (unroll-before-split)   commit ec4d3cd12
V3SplitVar                       (split_var .vlt driven)
V3Sched::schedule                ~L447
V3Clock::clockAll                ~L450   (sensitivity → if-guards)
V3Life / V3LifePost / V3Const / V3Dead   ~L455-464
V3ClkSkip::clkSkipAll            (if -fclock-skip)         ~L469
V3ClkSkip::clkSkipSinkAll        (if -fclock-skip-sink)    ~L473
V3Dirty::dirtyAll                (if -fdirty)              ~L478
V3Trace::traceAll                ~L484
V3ClkSkip::clkSkipEpochAll       (if -fclock-skip-epoch)   ~L489  (after trace, refuses mtasks)
... V3Order → V3EmitC → V3Partition → emit ...
```

`V3DfgOptimizer::optimize` runs **twice** — pre-inline and post-inline. Both
stages default ON at `-O1+` (`V3Options.cpp:2019-2028` sets
`m_fDfgPreInline`/`m_fDfgPostInline = level>0`). `-fdfg` is a master override
setting both; `-fdfg-pre-inline`/`-fdfg-post-inline` move a single stage;
`-fno-dfg-peephole` kills the peephole sub-switch.

`V3Unroll` is deliberately run **before** `V3SplitVar`
(commit `ec4d3cd12`): unrolling first exposes the per-element array reads
that `V3SplitVar` then turns into scalar variables, which is what collapses
the hybrid-trigger count (see §6.1).

---

## 3. The clock-skip family — the headline lever

All three are **opt-in** (`V3Options.h:393-395`, all default `false`, none
part of `-O<n>`), implemented in `src/V3ClkSkip.cpp` (≈4,275 lines).

### 3.1 `-fclock-skip` → `V3ClkSkip::clkSkipAll` (`V3ClkSkip.cpp:358`)

Guards each inlined instance's **combinational** statement group behind a
value-compare of the nets that combo actually reads (a shadow copy
`__Vclkskip*_r`). A gated core's `always_ff` already sits under its clock
trigger, but its *combo* copy shares one function called every eval — this
skips the combo when its inputs are unchanged.

- Guards up to `kMaxInputs=64` nets / `kMaxBits=4096`.
- Only `_ico_*` and `_comb__` functions are candidates
  (`guardFuncName`); clocked NBA functions are never guarded (they already
  run on the edge, and a counter on the edge isn't a pure function of
  inputs). NBA MTasks unchanged.
- Uses **value compare, not a hash** — a collision would skip a real change.
- **Caveat (documented in `V3Options.h:385-392`)**: it samples inputs at the
  top of the function before earlier statements update them, so a
  parent→child chain inside one function can be skipped with stale outputs.
  Refuses `--threads`/`--timing` (later narrowed). On the dense OoO core it
  was **+10.3% insns / +33% I1 misses — slower** (6.18M invalidation edges).
  Sparse synthetic fixture: 3.7–3.9×. Stays opt-in.

### 3.2 `-fclock-skip-sink` → `V3ClkSkip::clkSkipSinkAll` (`V3ClkSkip.cpp:842`)

Defers **multi-domain NBA combo** whose outputs only feed a strictly narrower
sink trigger set (e.g. a clock-gated subsystem) until one of those sink
triggers fires — refreshing lazily before NBA. Runs post-`V3Clock`,
post-`V3LifePost`, pre-`V3Partition::finalize`; **MT-safe** and `--timing`
safe (unlike `-fclock-skip`).

Mechanism: a **monotone backward fixed-point over sink trigger sets**
(`V3ClkSkip.cpp:980-1090`). Each candidate `_nba_comb__` entry records the
trigger set that writes it (`m_triggers`) and the trigger set of its
transitive readers (`m_sinks`, via `varSinks`). The effective trigger set is
the intersection; entries are grouped by their narrowed sink set `K`, and
each group emits a `__Vclkskip_sink_d<N>` dirty flag plus a
`VL_ATTR_COLD _clkskip_sink_refresh__<N>` hooked around `_eval_nba`.

Measured on a gated-core MC model: 850/879 `_nba_comb` per core (810.7 MB,
99.1% pure) targeted. Microbench: threads=1 **2.8–3.6×**, threads=2 +15%,
deep-sleep ~3.2×, all-awake ≈ parity. This is the compiler-side answer to
"don't evaluate logic for a clock-gated core" — the RTL clock gate alone
only removes ~4% because the shared combo functions still evaluate every
cycle.

### 3.3 `-fclock-skip-epoch` → `V3ClkSkip::clkSkipEpochAll` (`V3ClkSkip.cpp:1973`)

**The single biggest measured win in the fork.** A producer-epoch NBA skip:
it detects NBA updates whose producer state hasn't changed since last eval
and skips recomputation, emitting `__Vclkskip_ep_*` resident masks.

- Runs **after `V3Trace`** (`Verilator.cpp:489-491`) so internal
  dirty/settled masks are never traced while exact resident state keeps
  traced values bit-identical on skipped cycles. Refuses only `mtasks()`
  models (stat `Clock skip epoch unsupported model (mtasks)`); tolerates
  `--timing`.
- `collectEpochNbaSites` (`V3ClkSkip.cpp:1870`) walks `_eval_nba`
  trigger-ifs; candidate leaves require `callCount==1`, a non-top scope, no
  args.
- Purity gate: `isPureEpochStatementAllowed`/`isPureEpochTree`/
  `isPureEpochRange` (`V3ClkSkip.cpp:1249-1308`) — only provably side-effect-
  free trees are skippable.
- **Four spec families** recognized (`PipeHoldSpec`, `EpochNbaSite`,
  `V3ClkSkip.cpp:1861-1938`): `TwoStepSeq`, `PipeHold`, `ExtKeyedCascade`,
  `MutualFixedPoint` — plus cold-path invalidation at reset/initial/sequent
  writers. Epoch masks are built with `epochU64Const`/`epochZeroConstLike`/
  `epochOneBitConst` and per-lane `1<<lane` bit ops (`V3ClkSkip.cpp:1329-1366`).

Measured on the APU/VGSYS model (`--binary --timing --assert`):
`groups=18 calls=283 scopes=131 invalidators=332`; **13/13 sessions
byte-identical stdout**; wall **2.29–4.19×**; `vec4arith` 91.18G→46.35G
retired insns (**−49.2%**, 125,745→63,916 insns/sim-cycle), IPC 0.67→1.10,
38.9k→162.9k cyc/s. This reaches the same ~64–65k insns/cycle territory as
the hand-tuned per-model overlay *without* PGO/LTO — it is the
compiler-native generalization of that work. **Mutually exclusive** with the
hand-tuned emitted-C++ overlay approach (the guarded emission breaks that
parser by design). Interaction with the AST-level Lua policies and PGO/LTO
is untested.

Stage cost: 0.864 s / 733 MB on the full SoC+Venus design.

### 3.4 Supporting passes: `-fdirty`, `-fwake`

- **`-fdirty` → `V3Dirty::dirtyAll`** (`Verilator.cpp:478`, after clock-skip,
  before trace): arms **dirty bits** on stores to wide hybrid cuts that
  couldn't be split — replaces a full vector compare with a per-bit dirty
  flag the trigger already reads. Opt-in; on the reference core the
  `-fsoa -fprio -fwake -fdirty` bundle was +2% insns / no wall gain.
- **`-fwake` → `V3Wake::wakeAll`** (`Verilator.cpp:259`, early): builds an
  **inverted tag→waiter wakeup table** so a tag match finds waiters without a
  scan. Opt-in; ~1 site on the reference core.

Both are part of the "narrow the trigger set" theme: fewer bits tested per
eval, fewer functions entered.

---

## 4. DFG optimizer, sentinel observability, and packing

### 4.1 The DFG pipeline

`src/V3Dfg*.cpp` converts each module's logic to a **Data-Flow Graph**
(`V3DfgAstToDfg`), splits it into cyclic + acyclic components
(`extractCyclicComponents`/`splitIntoComponents`), optimizes each acyclic
component, then `V3DfgPasses::dfgToAst` converts back. Runs twice (pre/post
inline). Cyclic components are re-added unoptimized (most passes assume DAG).

`V3DfgOptimizer::optimize` (`V3DfgOptimizer.cpp:840-934`) is where the
opt-in peepholes fire — each gated by
`constRemoveXs() && fDfgPeephole() && fDfgPeepholeEnabled("<name>")`:

| Peephole | Flag | What it packs |
|---|---|---|
| `packBytePlanes` | `-fdfg-peephole-pack-byte-plane` | 8-bit concat LSB-first, one 64-bit var, offsets p,p+8,…p+56 → `((row>>p)&0x0101…)*0x0102040810204080` |
| `packPredicates` | `-fdfg-peephole-pack-predicates` | concat of 8–64 `valid & ~(veto & gate)` bits → packed `valid & ~(enable & veto)` |
| `packBitwiseMux` | `-fdfg-peephole-pack-bitwise-mux` | 8–64 adjacent 1-bit mux lanes → one word-level `DfgCond` |
| `guardEmptyMasks` | `-fdfg-peephole-guard-empty-mask` | lazy conditional around expensive scalar reductions gated by the same mask bits |
| `fuseTransposeReductions` | `-fdfg-peephole-fuse-transpose-reductions` | N×N transpose + masked OR-reductions → one shared vector (rows ANDed with broadcast mask) |
| `alignPayloads` | `-fdfg-peephole-align-payload` | guarded scalar shift of a common 64-bit seed per output word |
| `priority-scan` | `-fdfg-peephole-priority-scan` (in `V3DfgPasses.cpp:408`) | constant-index conditional trees over descending bit slices → `VL_CLOG2_I/Q` |

Toggle surface (`V3Options.cpp:1222-1228`, `V3Options.h:217,652-656`):
`-fdfg-peephole` (master, default on), `-fno-dfg-peephole`,
`-fdfg-peephole-<name>` / `-fno-dfg-peephole-<name>` per-name. Stats are
emitted as `Optimizations, DFG <label> packed …`.

**Measured**: `pack-byte-plane` isolated −43.6% insns (1.68×) but **no
surviving hot plane** on the APU model → not promoted. `fuse-transpose-
reductions` isolated ~6.9× but **−10% throughput** on the full MC build
(repartition shifted the critical path) → kept opt-in. `guard-empty-mask`
−0.83% real → rejected. `align-payload` −0.55% non-PGO, inconsistent on PGO
holdouts → opt-in. **Packing pays only where a dense, uniform bit-plane
actually survives to the hot path — verify with the walk-back (§8), don't
promote on isolated wins.**

### 4.2 Sentinel observability (`--dumpi-sentinel*`)

`--dumpi-<tag> <level>` is the generic debug-dump mechanism
(`V3Options.cpp:1184-1187`). The DFG optimizer honors several sentinel tags
(`V3DfgOptimizer.cpp:884,925-929`):

- `--dumpi-sentinel 1` → `sentinel_dfg.json` per phase, schema
  `v3-sentinel-dfg-1`: per-vertex `{id, op, file, line, bits, lsb, name,
  keep, module_refs, external_refs, inputs:[[slot,src,driverLsb,driverIndex]]}`.
- `--dumpi-sentinellineage 1` → same plus lineage (and `-optimized` phase).
- Related tags `sentinelserial`/`sentinelowners` feed move-dependency and
  final-AST receiver/writer/mask exports used by the offline analyzers.

These are **read-only structural snapshots** — they describe DFG shape for
offline analysis and *never authorize a rewrite by themselves*. Downstream
tooling classifies shapes (byte-planes, predicate concats, mux-lane runs,
transpose reductions, circular-age compares, scatter-eq masks, wide-mux
guards, bank contexts, shared addends, storage epochs, native-IP clusters)
and decides which `-fdfg-peephole-*`/overlay flags to request. The dumps are
the contract between the compiler and the policy layer (§10).

`V3DfgLineage` (`V3DfgLineage.h`) tracks vertex provenance across the
optimize pass for the lineage dump.

---

## 5. Word-vector / SIMD runtime kernels (the packing substrate)

`include/verilated_types.h` + `include/verilated_funcs.h` implement wide
(>64-bit) operations as **word vectors** — arrays of 32-bit `EData` words —
with SIMD tiers. This is the single biggest measured win in the fork.

### 5.1 Tier selection

`VL_SIMD_WORDS` (`verilated_types.h:98-105`):
- **16** — AVX-512 (`__AVX512F__` + `VL_SIMD_PREFER_512`)
- **8** — AVX2
- **4** — SSE2/NEON
- scalar fallback under `VL_DISABLE_SIMD` / `VL_PORTABLE_ONLY`

Sub-tiers keep mid-size vectors off the scalar loop:
- `VL_SIMD_HALF_WORDS = VL_SIMD_WORDS/2` (`:136`) — 8 under AVX2 (xmm), 4 under AVX-512.
- `VL_SIMD_QUARTER_WORDS = VL_SIMD_WORDS/4` (`:159`, AVX-512 only) — restores 4–7-word coverage.

Vector types use GCC/Clang `vector_size` (`VlSimdE/Half/Quarter`). Loads/
stores are **unaligned via memcpy**; lane `k` of a chunk depends only on
source words `k`,`k+1`, so whole-array aliasing is as safe as the scalar
loop. Scalar tails handle the remainder.

### 5.2 Kernels

`_vl_simd_load/store[_h/_q]`, `_vl_simd_or_lanes[_h/_q]`,
`_vl_simd_funnel_{f,h,q}`, and the `_vl_words_*` family:
`_vl_words_{and,or,xor,not,andnot}` (elementwise via
`VL_SIMD_ELEMENTWISE_` macro, `:317-321`), `_vl_words_{orxor,orall,xorall}`
(reductions → `VL_EQ_W`/`VL_CHANGEXOR_W`/`VL_REDOR_W`),
`_vl_words_{funnel,copy,zero,fill,disjoint}`.

The pass macros `VL_SIMD_FULL_PASS_`/`HALF_PASS_`/`QUARTER_PASS_`
(`:275-315`) emit a vector loop per tier then a scalar tail — so a 5-word
op under AVX2 uses one xmm vector op + tail instead of five scalar ops.

### 5.3 Hardware funnel (AVX512-VBMI2)

`_VL_HW_FUNNEL` (`:115`) enables `_mm512/_mm256/_mm shrdv_epi32` — a single
funnel-shift instruction per chunk vs three generic ops. Used by
`_vl_words_funnel` → `_vl_insert_WW`, `VL_SHIFTR_WWI`, `VL_SHIFTRS_WWI`,
`VL_SEL_WWII`, `VL_ASSIGNSEL`. Commit `716fa6d4e`. Absent on pre-VBMI2
parts → generic path.

### 5.4 What stays scalar (deliberately)

`VL_ADD/SUB/NEGATE/MUL_W` (carry chains), `_vl_cmp_w` (early-exit compare),
`VL_ONEHOT/COUNTONES_W` (branchy; `vpopcntdq` setup > savings at 4–7 words),
`VL_STREAML_WWI` (bit-serial), random-index `VlUnpacked`, init/reset/DPI
loops. SIMD is **not** applied where the access pattern or carry semantics
defeat it.

**Measured**: half+quarter tiers gave **−50.8% insns, −79.4% cycles, IPC
0.17→0.41** on the wide-word-heavy core — the largest single win. `-march`
matters: `SOFT_LADDER_BUILD_MARCH=x86-64-v3` default gave −51.5% Ir on the
unsplit model (≈0–5% once split+PGO, kept as free); `-march=native` +
`VL_SIMD_PREFER_512` gave −18.3% insns (mostly codegen). Remaining SIMD lane
— cross-instance lane-packing of replicated cores — is **not built**.

---

## 6. Other opt-in passes

All default-off unless noted; measured outcomes in §11.

### 6.1 `V3SplitVar` — variable splitting (the workhorse)

Splits packed vectors / wide vars into per-field or per-element scalars so
the NBA function moves one field with a load/store instead of a
shift-and-mask on a wide vector. Driven by a `.vlt` `split_var` control file
(grown 65→109 entries on the reference core; **keep refused entries** — the
pass is non-monotone: removing them dropped splits 92→52).

Fork changes:
- **Unroll-before-split** (`ec4d3cd12`): `V3Unroll::unrollAll` +
  `constifyAllLint` right after `V3Begin::debeginAll`, before
  `V3SplitVar::splitVariable`.
- **Dynamic-index element reads → mux tree**: `idx==N-1 ? e[N-1] : … : '0`
  for N≤16, looking through SEL/EXTEND/CCAST (commit `b596e96c9`).
- Top-down cross-module candidate discovery (`6fa24f6fa`), never split a
  function's return var (`44063db83`), refuse cross-module-referenced names
  (`8c69f297a`), register unpacked candidates before references
  (`453031b66`), re-walk live tree for packed split (`1856fe1b1`), skip
  nodes that left the tree (`819db5b8d`), register runtime-indexed element
  read once (`b596e96c9`).

Measured: splits 29→121, hybrid nodes 47,285→10,226; s11 Ir **−54%**, I1
−41%; server 1,443→2,996 cyc/s (×2.08). The `.vlt` table is generated from
`--report-unoptflat` output by an external autosplit helper.

### 6.2 `-fsplit-plan` → `V3SplitPlan::splitPlanAll`

Auto `attrSplitAuto` marking every variable in a combinational cycle for
split_var. **Over-splits** on the reference core (+80k Ir/cycle, +33%) —
opt-in, rejected for that model. The hand `.vlt` list beats auto.

### 6.3 `V3Case` / `-fcase-table`

`tryCaseTable` (before `replaceCaseFast/Complicated`) lowers a
constant-result `case` into a `ConstPool` `AstInitArray` + `AstArraySel`,
deduped via `AstConstPool::findTable`. Index 2–12 bits, ≥8 distinct labels,
arms must be `<lhs>=const`, `<=const`, `return const`, or
`fvar=const;goto exit`. **Measured regression +38% insns / +55% cycles** on
the reference core — tabled decode cases predict well as branches and the
load+index form costs more dynamic work than the compare-tree's early exit.
Gated behind `-fcase-table` (default off, commit `ba2adafb0`). An earlier
−23% claim was retracted (PGO confound).

### 6.4 `V3Unroll` / `V3Delayed`

- `--unroll-count 256 --unroll-stmts 131072` (defaults 64/30) are required —
  `--unroll-stmts 30` hits a BLKLOOPINIT limitation.
- `--unroll-roll-narrow N` / `--unroll-roll-min-trips T`
  (`rolledBodyIsCheap`, commit `87daf1eab`): keep a loop rolled when
  trips×nodes>N, dyn part-selects ≤64b, no split_var, 1-D array NBAs.
  Measured text −18/−20% but **Ir +36/+40%** (constant-index folding lost)
  → rolling rejected; the mechanism kept.
- **`V3Delayed` per-element NBA commit queue** (`rewriteLoopQueue`,
  `V3Delayed.cpp:324-441`): for array NBAs inside a loop that stays rolled,
  the body pushes `(index,mask,value)` and the NBA region drains in push
  order, closed at loop exit — replaces an O(table) shadow copy and retires
  BLKLOOPINIT. Scalar delayed assigns use `__Vdlyvset/lsb/dim/val` slots.
  `__Vsampled__` shadow copies measured ~0.1% (closed negative).

### 6.5 `-fsoa`, `-fprio`, `-fprio-oracc`, `-ftable-slice`, `-ftable`

- **`-fsoa` → `V3Soa`**: converts packed arrays to struct-of-arrays element
  tables. On the reference core: 56 arrays converted, 13,800 refusals
  (7,278 blocked by ports/split_var/public; 6,530 dtype); hot arrays fail
  the "every access per element" precondition (whole-entry reads). Neutral
  to negative (+2.2% bundled). True field-level SoA is a **new pass, unbuilt**.
- **`-fprio` → `V3Prio`**: lzc/one-hot loops → `VL_LZC_*` (51 lowered,
  −1k Ir on reference). `-fprio-oracc` (`tryOrAccumulate`, gated to loops
  `V3Unroll` can't unroll, commit `0a13fbfde`): `if (m[i]) out|=W'(i)` →
  `if (VL_ONEHOT0_*(m)) acc|=VL_CTZ_*(m)` width-tiered. **Measured +14.8–40%
  insns** (serial ctz/blsr chain vs early-exit scan) → opt-in only.
- **`-ftable-slice` → `V3Table`**: slices wide-input tables by output
  support mask. 2,237/2,265 tables sliced but **+6k Ir/cycle** → opt-in,
  rejected.
- `-ftable` (default machinery): lookup-table creation for constant
  functions.

---

## 7. Emitted-code quality (V3EmitC / V3Premit / V3Const / V3Task / V3Expand)

- **`V3EmitCFunc::scanCoveredInit`** (commit `d9d57fd83`,
  `src/V3EmitCFunc.h:372`, applied at `:1421`): func-local
  `VlWide` vars whose unconditional covering writes precede any read skip
  the `emitVarReset` zero — `VL_ZERO_W` sites 4,325→179 (−96%), ~−0.7%
  insns. Kept (free).
- **`V3Premit`** (commit `00ed44728`): lowers a wide `ASSIGN(var,
  CONCAT-tree)` into one part-select assignment per leaf (`widthMin()`);
  never into STMTTEMP. `VERILATOR_NO_CONCAT_LOWER` is a bisect knob.
- **`V3Const::replaceAssignMultiSel`** merge refused above `VL_QUADSIZE`
  (patch kills an O(n²) `VL_CONCAT_WIW` chain; s11 Ir −18%, concat calls
  133→0). `V3Const` part-select merge into a wide (>64-bit) concat refused
  (`1878fd755`); adjacent constant part-select drivers coalesced only while
  result fits QData (`706fb1cd7`, `589bb8c7c`).
- **`V3Task` constant-actual substitution** (commit `2d418315f`): a constant
  actual is substituted into the inlined body instead of copied — **−17%
  Ir** alone.
- **`V3Expand`** keeps `EQ/NEQ` and reductions above `--expand-limit 64` as
  runtime calls instead of inlining (`ac3c3927e`) — avoids code bloat.
- **`VL_CONSTHI_W_*X`** zero-fill overflow fixed as `VL_C_END_HI_`
  (`2321008fa`); `_vl_insert_WI/WW` bounds clamped (`hbit`→`rbits-1`,
  early return `lbit>=rbits`) — a pre-existing OOB write.
- **`VlDeleter`** empty-drain pending bit (+16% leaf).

---

## 8. Profiling methodology — the walk-back

This is the evidence engine behind every promoted lever. It lives mostly in
the regression tooling *outside* this directory, but the **artifacts it
consumes are all produced here** — generated `.cpp`, the ELF, `perf`
captures, and the `--dumpi-sentinel*` JSON. Described generically:

### 8.1 Capture

- `perf record -e instructions:u -c <period> --buildid-all` — sample on
  retired instructions, not time. `--buildid-all` matters: captures are
  joined to ELFs by build-id/ELF SHA-256, never across different binaries.
- `perf stat -x, -e instructions:u,cycles:u,task-clock` for counters;
  L1I/iTLB misses for locality.
- Retired instructions (`Ir`) are the deterministic metric; wall time on a
  shared host is not.

### 8.2 Ingest → indexed sidecars

Disassembly (`objdump -d -M intel`) + symbol sizes (`nm -S --size-sort
--defined-only`) are ingested into a queryable store (sqlite) as
functions/basic-blocks/calls. Sampled IPs join back through the ELF
build-id. An **immutable native index per ELF** plus a **per-capture
sidecar** keeps captures reproducible; broken snapshots are rejected, not
recorded as zero. Denominators always keep unresolved and other-DSO period.
Symbol aliasing matters — nine names aliasing one entry lost thousands of
samples until exact `nm` entry aliases + verified instruction offsets were
used.

### 8.3 Walk-back and block selection

The objdump **hot-path analyzer** walks disassembly backward from sampled
IPs to basic blocks → functions → generated `DepSet_*` instances. The
**sentinel execution ranker** then ranks functions once per event and
selects, within each function, basic blocks by descending period until
**≥90% of self-period** is covered. (These are companion regression tools;
the in-tree contract they consume is the generated `.cpp`, the ELF, and the
`--dumpi-sentinel*` JSON described above.)

Measured selection quality: top-50 functions → 50,334/812,803 static
instructions (6.19%) retained **79.43%** of those functions' holdout weight
= 36.16% of the whole event. A warm-selected set (16,837/230,190 insns)
retained 83.13% of cold weight.

**Cross-tape vs holdout**: validate a block selection made on one stimulus
against a *second* tape (cross-tape) and a never-trained tape (holdout).
Symbol shares generalized (45.28→45.23%) but one instance pair retained only
53–57% — **do not specialize a selection to a single tape.**

### 8.4 Attribution rules

Generated call hierarchy is `eval_step → eval → eval_nba → i_top__N`.
NBA trigger guards dispatch primary vs fixture instances. Attribution uses
**indexed direct calls/tail-jumps only — never stacks or dispatch time**.
Shared helper bodies are charged once, never multiplied by lanes/call-sites.
Static caller paths are "possibilities," not sampled stacks.

### 8.5 Structural walk-back to DFG

Correlate native hotspots back through generated `DepSet_hXXXX__N.cpp` →
`--dumpi-sentinel` JSON snapshots → originating `file:line`/op census to
find candidate DFG-level rewrites — **without claiming expression survival
or removable cost**. Generated lines are not exact SV/DFG bindings; a hot
line's static reference count badly misrepresents a mixed function.

### 8.6 The golden rules (all measured)

- Measure in **instructions**, not seconds.
- Byte-identical stdout / RVFI trace SHA is the **exactness gate**.
- Verilator output is **nondeterministic** (`unordered_*` iteration in
  V3Sched/V3Order/V3SchedPartition) → ±20–22% dynamic-insn swing
  run-to-run. **A/B must reuse the identical generated `.cpp`** — never
  re-verilate for a fair comparison.
- Runtime-header layout changes ODR-corrupt incremental ccache builds →
  `CCACHE_DISABLE=1` when headers change.
- Static site counts ≠ dynamic weight — rank by sampled IP/caller
  attribution.
- Wall-time claims on a shared host are rejected; only instruction counts
  and byte-identity are trusted.

---

## 9. Build / PGO / `-march` / snapshot

### 9.1 C++ PGO (the biggest build lever)

`T16_PGO=1` / profile-generate → train on a representative run →
`-fprofile-use -fprofile-correction -freorder-blocks-and-partition`.
`__Syms` compiled `-O1` (its `-O2` compile killed at 1h on the 30 MB TU).

Measured: spin ×3.5–3.6 vs pinned (13.8k→49.4k cyc/s); server MT4
924→3,379 cyc/s (×3.66); single-core split+PGO 29k→56k cyc/s.
**Broad near-whole-model PGO+LTO beat selective** (7/17-TU) PGO: 1.49–1.57×
broad, text 6.27M→5.02M, iTLB misses 80.86→5.11M (the big layout win).
Selective LTO alone *regressed* (+2.57% insns).

### 9.2 Verilator-native profiling

- `--prof-pgo`: run with `+verilator+prof+exec+start+1` → emits
  `profile.vlt` with *measured* MTask costs (1.6–9.7G ticks vs predicted
  ~0.1–0.2M) → re-partition. **Measured: no gain** — the model is
  sync-bound, not cost-misprediction-bound. Not in the default build.
- `--prof-exec` + `verilator_gantt`: execution profile; the fork adds
  `EVAL_LOOP_BEGIN/END` records bracketing each act/nba iteration
  (commit `83d24ed6e`; stock 5.008 never emitted them).
- `--prof-cfuncs`/`verilator_profcfunc`/`-pg` mcount for CFunc attribution
  (23% overhead — discount it).
- `+verilator+debug` dumps active triggers (needs `VL_DEBUG` build; `-DVL_DEBUG`
  itself ≈0.2% dynamic since bodies are `constexpr`-deleted).

### 9.3 `--savable`, `--assert`, public probes

- `--savable` snapshots model state for checkpoint/restore (used by the MC
  checkpoint flow). Incompatible with `--coverage` (`V3Options.cpp:865`).
- **`--assert` tax is not the assertions themselves** — it's the ungated
  `parallel_case` match vector (`V3Assert.cpp:292-341`): N `AstEq` +
  `AstOneHot0` evaluated every cycle regardless of `assertOn()` (~39.6k
  `VL_STOP_MT` sites on the reference core). `--public-flat-rw` is needed to
  drop `--assert` when the TB probes `__PVT__` members kept alive by
  assertions.
- Hierarchical probes into `__PVT__` require `/*verilator public*/` or a
  `-G<var>=<val>`/`.vlt` `public` declaration so the member is emitted —
  otherwise the generated model has no such symbol and the testbench won't
  link. (A build that compiles the TB with assertions but *without* the
  public-probes define hits exactly this; the fix is to enable the probes
  path or drop `--assert`.)

### 9.4 `-march` and SIMD preference

- `-march=x86-64-v3` (build default): free, kept.
- `-march=native` + `-DVL_SIMD_PREFER_512`: enables the 16-word AVX-512 tier
  (§5). Requires AVX-512 host; VBMI2 needed for the funnel fast path.
- `VL_DISABLE_SIMD`/`VL_PORTABLE_ONLY` force the scalar path (correctness
  reference / non-x86).

---

## 10. Policy-driven flag selection (the sentinel/Lua concept)

The fork pairs the compiler's structural dumps with an **external policy
layer** that decides which opt-in flags/overlays a given model should get.
The policy is *data-driven off the sentinel snapshots*, not hard-coded:

- **Phase 1 (pre-verilate)**: a policy inspects the design's flagged DFG/AST
  shapes (via `--dumpi-sentinel*` and related probes) and *declares* the
  `-f...` flags + dump tags for the verilation command — e.g.
  `-fclock-skip-sink`, `-fdfg-peephole-pack-bitwise-mux`,
  `-fclock-skip-epoch`, `--dumpi-sentinel 1`.
- **Phase 2 (post-emission)**: the same policy reads overlay/phase markers
  in the emitted snapshots and selects *specific generated function/TU
  symbol groups* for special compile flags (e.g. append `-O3` to only the
  hot `DepSet_*` objects via a make overlay). The resolver refuses
  missing/ambiguous TU matches.
- Policies are keyed by **measured shape counts**, not names — e.g. select
  `pack-byte-plane` only when the sentinel census finds surviving byte-plane
  concats on the hot path; select `-fclock-skip-epoch` when NBA scopes match
  the four families. A `--dfg-plan` mode scans dumps and requests flags only
  when concrete lane shapes match (it *rejected* `guard-empty-mask` on the
  APU image because an isolated REDOR-over-AND isn't a private bank).
- Manifests record the policy hash + per-command elapsed time, separating
  "applied" overlays from empty policies.

**Generic extrapolation**: any large design benefits from the same loop —
(1) baseline `perf record instructions:u` + walk-back to find the hot
`DepSet_*`/functions; (2) `--dumpi-sentinel*` to classify the DFG shapes
inside those functions; (3) request the matching opt-in `-f` pass or emitted-
code overlay; (4) re-run the walk-back to confirm the shape is gone and the
instructions dropped; (5) holdout-validate on an untrained stimulus. The
policy layer is what turns "we have 14 opt-in passes" into "this model gets
exactly the 3 that its hot shapes support."

---

## 11. Ranked outcomes — banked vs neutral vs reverted

### Banked wins (kept in default or recommended)

| Lever | Mechanism | Measured |
|---|---|---|
| C++ PGO + LTO | `-fprofile-generate/use`, broad | ×2.2–3.6 wall; server 924→3,379 cyc/s |
| `V3SplitVar` + unroll-before-split + dyn-index mux | §6.1 | s11 Ir −54%; server ×2.08 |
| `V3Task` const-arg substitution | §7 | −17% Ir |
| `V3Premit`/`V3Const` concat merge cap | §7 | −18% Ir; concat calls 133→0 |
| Word-vector SIMD half/quarter tiers | §5 | **−50.8% insns, −79.4% cycles** |
| `-ftrigger-words` (default on) | §1.1 | −7.8% Ir/cycle |
| `--threads 2` (match parallelism) | §1.3 | −84% cycles vs threads=4 |
| Packed-row/column/mux overlays | §10 | +67.8% cyc/s median |
| Sentinel/DFG Lua lowering rounds | §4,§10 | 449→1,218 cyc/s (×2.72) |
| `-fclock-skip-epoch` | §3.3 | wall 2.29–4.19×, −49.2% insns |
| `-fclock-skip-sink` (gated cores) | §3.2 | 2.8–3.6× microbench; +15% MT |
| `-march=x86-64-v3` / `native`+PREFER_512 | §9.4,§5 | −51.5% Ir unsplit; −18.3% insns |
| Dead-init elimination (`scanCoveredInit`) | §7 | −0.7% insns (free) |
| `VlDeleter` pending bit | §7 | +16% leaf |

### Measured ~nothing / negative / reverted (do not re-try blindly)

| Lever | Outcome |
|---|---|
| `--prof-pgo` re-partition | no gain (sync-bound) |
| `hier_block` per core | 2.1× slower (build-time only) |
| RTL clock-gate alone | ≈+4% net (combo still evaluates) |
| `-fclock-skip` causal cache | +10.3% Ir dense core; opt-in |
| `-fsoa -fprio -fwake -fdirty` bundle | +2.2% Ir, no wall gain |
| `-fsplit-plan` auto | +33% Ir (over-splits) |
| `-ftable-slice` | +6k Ir/cycle |
| `--unroll-roll-narrow` | +36–40% Ir |
| `-fcase-table` | +38% insns / +55% cycles |
| `-fprio-oracc` | +15–40% insns |
| cv-sleep / futex mtask waits | +39% / +50–62% insns — reverted |
| V3Partition coarsening cap | reverted (parallelism known only post-pack) |
| GCC 16.2 vs 13.3 runtime | +14.3% insns — keep 13.3 |
| Rolled loops, PMP assert rewrite, lower -O, memoized cones, fuse-transpose on full build, empty-mask guard, lane-order pruning on real model, read-only-RHS ORC, scalar islands | all nil/negative |

### The three structural levers (ranked by evidence)

1. **Parallelism in the design, not the partition** — the partition can't
   create parallelism the logic doesn't have; `hier_block` failed, so the
   working form is *match `--threads` to measured parallelism*.
2. **Not simulating idle/gated logic** — realized properly only via
   `-fclock-skip-sink`/`-fclock-skip-epoch`, not RTL clock-gating alone.
3. **Shrinking per-cycle instruction footprint** — SIMD word kernels,
   split_var, trigger-word guards, DFG packing, dead-init elimination.

Composite estimate for a multi-core server boot: ×2.3–10.8 only with all
three at optimistic ends; a 1–2G-cycle kernel at 15–40k cyc/s = 7–37h on a
6-core host.

---

## 12. Specificities & anchor index for further work

Quick map from mechanism → file:

| Mechanism | Anchor |
|---|---|
| Flag surface | `src/V3Options.cpp:1215-1258`, defaults+measured notes `src/V3Options.h:355-414` |
| Pass ordering | `src/Verilator.cpp:221-263` (early opt-ins), `:447-493` (sched→clock-skip→trace→epoch) |
| Clock-skip (3 variants) | `src/V3ClkSkip.cpp` — `clkSkipAll`:358, `clkSkipSinkAll`:842, `clkSkipEpochAll`:1973; purity `:1249-1308`; families `:1861-1938` |
| Dirty / Wake | `src/V3Dirty.cpp`, `src/V3Wake.cpp` (called `Verilator.cpp:259,478`) |
| DFG optimizer + peepholes | `src/V3DfgOptimizer.cpp:840-934`; toggles `src/V3Options.h:217,652-656` |
| Sentinel dumps | `dumpSentinelDfg` `V3DfgOptimizer.cpp:574`; tags `V3Options.cpp:1184-1187` |
| Partition / cost model | `src/V3Partition.cpp` (cpLimit ~:2780, `PartParallelismEst`, `--threads-max-mtasks`) |
| Thread runtime | `include/verilated_threads.h` (`VlMTaskDoneMask`, `VlWorkerThread`, `VlThreadPool`) |
| SIMD word kernels | `include/verilated_types.h:88-325`, `include/verilated_funcs.h` |
| Trigger words | `V3Options.h:405-409`, `V3Clock::createSenseEquation` |
| SplitVar | `src/V3SplitVar.cpp` + `.vlt` `split_var` table |
| Case table | `src/V3Case.cpp` `tryCaseTable`, flag `-fcase-table` |
| Unroll / Delayed NBA | `src/V3Unroll.cpp` (`--unroll-roll-narrow`), `src/V3Delayed.cpp:324-441` (`rewriteLoopQueue`) |
| SoA / Prio / Table-slice | `src/V3Soa.cpp`, `src/V3Prio.cpp`, `src/V3Table.cpp` |
| Emit / Premit / Const / Task / Expand | `src/V3EmitCFunc.h:372,1421` (`scanCoveredInit`), `src/V3Premit.cpp`, `src/V3Const.cpp`, `src/V3Task.cpp`, `src/V3Expand.cpp` |
| Profile records | `EVAL_LOOP_BEGIN/END` in `src/V3Sched.cpp`, `include/verilated_profiler.*` |

**Open / untested seams for further work** (from the measured dead-ends):
- Two-pass/deferred partition so `parallelismFactor` is computed *after*
  packing (the only way to fix the MT sync-bound ceiling).
- Instance-partitioned scheduling inside `V3Sched`/`V3Order` (what
  `hier_block` actually needs to not be 2.1× slower).
- Field-level (not element-level) SoA — current `V3Soa` can't reach hot
  packed arrays that are ports/split_var/whole-entry-read.
- Cross-instance lane-packing of replicated cores for SIMD (not built).
- `-fclock-skip-epoch` × Lua-policy × PGO/LTO stacking — explicitly untested.
- The epoch pass refuses `mtasks()`; extending it to MT is unexplored.
- A `-fclock-skip` fix for the parent→child-in-one-function stale-input
  hazard (`V3Options.h:385-392`) would let it run on `--threads`/`--timing`.

---

## 13. Provenance

- Base: Verilator **v5.008**; fork branch carries the `g6lc` perf series.
- Headline commits: `298f7e683` (`-fclock-skip-epoch`),
  `f1de8dec8`/`3a75b089e` (DFG peepholes + sentinel + `-fclock-skip-sink`),
  `f7fa71520` (word-vector kernels + trigger guards + causal-cache repair),
  `1556002c9`/`71fe4877d`/`716fa6d4e` (SIMD tiers + funnel),
  `ec4d3cd12`+V3SplitVar series, `87daf1eab` (unroll-roll-narrow + NBA
  queue), `b4902cd11`/`63c0953ce` (opt-in pass bundle), `83d24ed6e`
  (EVAL_LOOP records), `d9d57fd83` (dead memset skip), `2d418315f`
  (const-arg subst), `2321008fa`/`00ed44728`/`ac3c3927e`/`20e9b4ae1`
  (emit/const/premit/sched fixes).
- Reverted (kept in history as negative results): `410921e33`+`fee110c8d`
  (cv-sleep), `8dfb42597`+`350e57f24` (futex wait), `fd3f6b1be`+`f590db147`
  (partition coarsening cap).
- Worklog in this tree: `apu-performance.md` — the S0→S6 evidence-gated
  campaign (fixture isolation, cross-tape walk-back, native-family selection,
  broad PGO/LTO, and the `-fclock-skip-epoch` promotion) whose measured
  outcomes are consolidated in §11 above.
