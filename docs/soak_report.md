# Clone soak and performance

This is clone-only stability, deterministic replay and timing evidence. No original
executable or reference runtime is launched. Detailed mission reports, scripts,
maps, raw tick hashes and profiles stay in ignored `work/` output. The campaign
workload uses the user's installation; the public tests contain invented inputs.

## Method

`tests/test_soak.cpp` advances the independent simulation for an exact tick budget,
serializes and deserializes its command log, and replays from the initial world.
It compares the initial state, every subsequent tick boundary and the final state.
AI commands are recomputed during replay. A mismatch fails at its first boundary.
Two submitted production pause/resume commands also exercise command serialization.
The test checks simulation clock progress and records actual AI town timer changes,
accepted AI events, object/effect peaks and the first mission outcome tick.

For the campaign stress control, every non-neutral side uses the clone planner,
including sides normally played by a human. After an outcome, the diagnostic
continues simulation to the requested horizon without clearing the outcome or
changing the mission script. These controls exercise long simulation updates;
they do not demonstrate normal campaign reachability, balance, sustained opposition
in every mission, or victory. Existing script/controller approximations remain.

`test_ai --soak 60000` extends the existing sustained-opposition fixture: durable
halls and guards, synthetic ranged recruits, constrained technology and rich
terrain. Every tick must match a second viewing side and command-log replay.
Five-minute windows require offensive waves, firing, casualties and births, with
firing from both sides. The final partial window must be at least 1,800 ticks.
This is an artificial pressure test, not a campaign balance measurement.

Tick timings use `steady_clock` around `World::begin_tick` and `GameSim::tick`.
They exclude state hashing, replay comparisons, report output and test snapshots;
they include AI, economy, combat, movement and fog. The mission probe reports mean,
median, p95, p99 and maximum milliseconds; the skirmish reports mean and maximum.
Timing assertions are deliberately absent from CTest because shared runners and
instrumentation can change wall time. A successful process alone is insufficient:
the runner rejects incomplete horizons, inactive AI, malformed reports, failed
replay, sanitizer diagnostics and failed namespace isolation.

## Reproduction

Build inside the worktree with no private reference inputs:

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release -DAZTEC_GEN_DIR=
cmake --build build --parallel 2
ctest --test-dir build --output-on-failure
ctest --test-dir build -L soak --output-on-failure
python3 -I tools/soak.py --build build --game /absolute/path/to/game \
  --ticks 20000 --skirmish-ticks 60000 --timeout 7200 --output work/soak-release

cmake -S . -B build_sanitize -DCMAKE_BUILD_TYPE=RelWithDebInfo \
  -DAZTEC_SANITIZERS=ON -DAZTEC_GEN_DIR= -DGAME_DIR=
cmake --build build_sanitize --parallel 2
ASAN_OPTIONS=detect_leaks=1:halt_on_error=1 \
  UBSAN_OPTIONS=halt_on_error=1:print_stacktrace=1 \
  ctest --test-dir build_sanitize -L 'unit|soak' --output-on-failure
ASAN_OPTIONS=detect_leaks=1:halt_on_error=1 \
  UBSAN_OPTIONS=halt_on_error=1:print_stacktrace=1 \
  python3 -I tools/soak.py --build build_sanitize --game /absolute/path/to/game \
    --ticks 20000 --skirmish-ticks 60000 --timeout 21600 --output work/soak-sanitize
```

Use fresh output directories. The Linux runner pins copies of the binaries,
records their SHA-256 and sanitizer options, and creates a separate private game
copy for every mission. Immutable resources use symlinks; mutable configuration,
Maps/Saves directories and profiles are private. Each process runs with dummy SDL
drivers under `timeout -s KILL` and `unshare -rn`. Runtime automation variables are
removed. Isolation failure is retained as a failure; there is no direct fallback.
`--jobs N` permits parallel workloads for throughput; use the default
`--jobs 1` and alternating repeated binaries for performance comparisons.

The portable `soak` CTest label contains fifteen invented 240-tick worlds, a
3,600-tick sustained skirmish and runner failure controls. Linux ASan/UBSan and
native Windows/macOS jobs select `unit|soak`; the full Release suite includes it.
No private installation or Linux namespace facility is required for these CTests.
The full installation sweep is a separate local acceptance check.

## Local verification

Measurements use Linux on a virtualized Intel Core i7-14700KF host with GCC 15.2,
Release optimization and a separate RelWithDebInfo ASan/UBSan build. This is not
a five-year-old laptop measurement. Parallel sweeps share the host; maximum
latencies include scheduler interference and are not portable hardware limits.
The initial acceptance sweeps use `--jobs 15`, with Release and instrumentation
running concurrently. Interrupted instrumented attempts of the two largest cases
are repeated separately with the same pinned binaries, fresh private inputs and
a six-hour process budget: mission 13 uses virtual CPU 0 and mission 14 CPU 2.
Interrupted attempts are not counted as completed horizons. Reported percentiles
belong to individual mission distributions; the worst mission p99 is not a pooled
campaign percentile.

The Release suite finishes with 82 passed tests and six expected skips (88 entries).
The instrumented `unit|soak` suite passes all 81 selected tests with local
leak detection disabled for the tracing restriction below. The short `soak`
selection passes all three entries. Separate private format and engine checks
also pass with dummy SDL under `unshare -rn`. Pre-commit passes for tracked and
new files. Hosted CI and native Windows/macOS execution remain unverified locally.

Verified long-run coverage as of 2026-11-29:

| Profile | Completed campaign cases | Forward / replay ticks | Mean ms/tick | Worst mission p99 ms | Maximum ms |
| --- | ---: | ---: | ---: | ---: | ---: |
| Release | 15 / 15 | 300,000 / 300,000 | 13.764 | 138.177 | 389.319 |
| ASan/UBSan, local leak detection disabled | 13 / 15 | 260,000 / 260,000 | 54.401 | 415.440 | 1,010.427 |

All fifteen Release campaign diagnostics complete 20,000 forward ticks and 20,000
replayed ticks each: 300,000 ticks per pass. Every mission records AI timer
advancement on every forward tick. The tick-weighted campaign mean is 13.764 ms;
the worst individual-mission p99 is 138.177 ms and the campaign maximum is
389.319 ms. Mission 14 is slowest at 65.257 ms mean and 138.177 ms p99. Thus the
83-ms target is not met at the tail on this shared host, and headroom on an older
laptop remains unverified. Aggregate peaks are 1,403 retained object slots and
42 active effects. One mission reaches a terminal outcome before the diagnostic
horizon; its remaining ticks follow the post-outcome stress method above.

The full instrumented campaign acceptance remains incomplete for missions 13 and
14. Repeated agent interruptions ended their process sessions before successful
completion records were written, including the longer-budget attempts. The sandbox
also denies connection to a persistent user session service. These attempts are
excluded from the totals; they establish neither a completed horizon nor a
sanitizer failure. The supplementary fixed-CPU Release timing attempt was also
interrupted and supplies no additional timing claim. Completing the two missing
instrumented cases requires an uninterrupted execution window using the method
above. No crash or desync was observed in the completed cases.

For the thirteen completed instrumented campaign cases, every initial and tick
boundary matches Release exactly: 260,013 raw boundary hashes. Every case completes
20,000 forward and replay ticks with AI timer advancement on every forward tick.
All fifteen short synthetic state and trace hashes also match across profiles.

The final Release 60,000-tick AI-versus-AI run passes every replay/view boundary
and all 17 pressure windows, including the final 2,400-tick window. Its measured
mean is 4.708 ms/tick and maximum is 19.022 ms on this host. Aggregate pressure:
5,815 accepted launch events, 5,972 shots, 815 losses and 1,052 births. Its retained
object count at completion is 1,056; this is diagnostic storage growth, not a
leak verdict. Its final state hash also matches the pre-optimization run.
The ASan/UBSan skirmish also completes all 60,000 ticks, replay/view checks and
17 pressure windows without a diagnostic. Its mean is 17.505 ms/tick and maximum
92.914 ms; all window metrics and the final hash match Release exactly.

## Optimization and evidence boundaries

A GNU sampling profile of a 20,000-tick campaign diagnostic attributed about 40%
of sampled CPU time to fog updates and sight stamping. Movement steering, flow
fields and AI placement were additional costs. The changes preserve arithmetic,
scan order and tie breaks:

- Merge fog bytes with an OR reduction for the change flag, allowing vectorization
  without a conditional store per vertex. Reuse the temporary vision buffer across
  sides within a tick.
- Reserve the bounded placement-preview capacity once per candidate.
- Resolve the first eligible hall once while a placement search reads an
  unchanged world. Automatic construction retries stop after centre radius 11:
  supported bodies extend at most four tiles, and every occupied body cell must
  remain within seven tiles of the hall on each axis. Later centres cannot pass
  the existing placement rule. Site order and the first accepted site are retained.
- Memoize wall proximity per movement class and navigation identity, invalidating
  it on terrain/blocker changes. Tests compare every cached cell against the
  direct eight-neighbor predicate, including copied grids and boundaries.
- Reuse goal-rooted integration matrices for identical goals, movement class,
  wall penalty and passability. The shared per-navigation cache has 128-entry and
  16-MiB payload limits. Revision-only changes reuse costs but recompute versioned
  hashes; each field still points to its current grid. Cold/cached matrix, step,
  hash, invalidation and eviction checks cover these cases.
- For blocked A* destinations, stop after reaching a certified lower bound on
  closest approach. The bounded local probe cannot turn an isolated island into
  another whole-map scan. Nonnegative, non-overflowing costs preserve the exact
  first-on-ties endpoint, cost and parent chain. An exhaustive mode differentially
  checks complete paths across synthetic grids and all movement classes. Only
  the diagnostic expansion count changes; it records the reduced search work.
- Stop an AI site search after the first valid candidate when all candidates have
  score zero; keep the complete resource-ranking search for economic sites.
- Memoize identical legacy A* queries per simulation, including failed paths and
  occupancy detours. Lookup checks every query argument and every passability
  cell for all three movement classes, not only a revision or fingerprint.
  Redundant blocker reference counts and revision changes can reuse a route
  when movement is unchanged; simulation state hashes still retain both.
  Unchanged grid copies carry a shared identity; mutation detaches that identity,
  allowing constant-time reuse without confusing different temporary grids with
  equal revision numbers. Other candidates still require complete cell equality.
  Identical grids share
  immutable snapshots. Least-recently-used eviction limits the cache to 512 routes
  and 4 MiB of grid/route payload; oversized queries use uncached A*. Resetting a
  simulation clears its cache. Cached paths, costs, found status and
  expansion counts match the underlying query, and derived cache contents are
  excluded from saves and state hashes.

Synthetic cache regressions compare full results with uncached A*, including
terrain changes, dynamic blockers, distinct occupancy copies with equal revision
numbers, reset, entry/payload eviction and oversized snapshots. The later campaign
profile identified path search, wall proximity and flow fields as about 94% of
sampled CPU time in a slower workload, motivating the route memoization separately
from the fog optimization.

Three alternating before/after startup probes, each 120 ticks and pinned to the
same virtual CPU, produced median means of 33.80 and 14.91 ms/tick (about 55.9%
lower). Every paired tick transcript matched. These probes ran alongside other
checks; they are a bounded comparison, not a full-horizon speedup claim or an
older-laptop measurement. A separate 2,000-tick prefix also matched all 2,001
boundaries exactly. Detailed timings and transcripts remain private.

Before/after deterministic traces are a regression check, not original-game parity.
Native Windows/macOS execution and a five-year-old laptop require their own runs.
Local leak detection is also separate: LeakSanitizer exits with its documented
ptrace incompatibility in this sandbox. Local instrumented runs therefore use
`detect_leaks=0`; CI retains `detect_leaks=1`. No leak-free claim follows from local
ASan/UBSan success.
