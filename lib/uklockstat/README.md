# uklockstat: opt-in SMP lock-contention counters

`CONFIG_LIBUKLOCKSTAT` adds per-family counters (acquisitions, observed
failed attempts, acquire-path TSC cycles) to a fixed set of instrumented
lock sites (`enum uk_lockstat_id` in `include/uk/lockstat.h`). The knob is
opt-in (`default n`) and compiles out completely when disabled: with the
knob off, every instrumented object is symbol-, size- and
(after `__LINE__` immediate masking) disassembly-identical to an
uninstrumented build.

## Counter semantics

- Counters aggregate all instances of a lock family with lock-free
  `__atomic_fetch_add` on `__u64` fields. A live snapshot
  (`uk_lockstat_read()`) is **not transactional** across the three fields.
- Contention is *observed failed acquire attempts*, not inferred from
  elapsed cycles. The enabled build probes with one trylock, which
  perturbs timing; the failure is observable but not an exact measure of
  the uninstrumented lock's behaviour.
- Counters are sharded by CPU: one cache line per `(shard, family)`
  (`UK_LOCKSTAT_NSHARDS = 8`, shard = `uk_pcpuvar_cpu_idx % NSHARDS`), so an
  instrumented acquire touches only its own CPU's line. `uk_lockstat_read()`
  sums the shards; `uk_lockstat_read_shard()` is the per-shard view, which is
  how one tells a hot lock apart from a hot lock *family* - in the total,
  four CPUs hammering one lock and one CPU hammering it look identical.
  Padding alone (one line per family, no shards) removed cross-family
  bouncing but left same-family bouncing, and that is what this measures.
  [Ticket 158]
- **The counter is part of what you measure; cost it before believing a
  cycle column.** With one line per family, the Track B.0 uktest image at
  `-smp 4` reported `schedcoop qlock acq=400M failed=3.8K cycles=19.0e9` -
  roughly 24% of a 4-CPU budget of cycles in the *acquire path* of a
  per-CPU lock with 0.0009% failed acquires - because four cores
  `LOCK XADD`-ing one shared line ~50M times a second each is what those
  cycles were. Sharded, the same run reads `acq=609M failed=3.2K
  cycles=28.6e9 cyc/acq=47`, and the run itself got faster: same workload,
  same 26 s window, 209M more acquisitions completed (~34% more yield
  iterations), soak `ok` 43.5k -> 47.4k. Against the same image with the
  knob off, `ok` is 51.0k, so the observer costs ~7% of that workload's
  throughput sharded and ~15% unsharded. Read `cyc/acq`, `failed/acq` and
  the `acq/shard` line, not the raw cycle total; the dump prints the
  sampling window so a cycle total can be turned into a rate.
- Acquire-path cycle deltas are computed with `uk_lockstat_delta()`,
  which clamps negative deltas to zero. RDTSC is not serialized and the
  ukvmem VAS waiter yields and can migrate, so slight cross-CPU TSC skew
  can make the second read land below the first; unclamped, that
  underflows to ~`UINT64_MAX` and poisons the family total.

## Getting the report out

Two mutually exclusive-by-one-shot paths, both printing the table once
via `uk_pr_warn()` (visible at the default print level):

1. **Auto-dump thread** (`CONFIG_LIBUKLOCKSTAT_DUMP=y`, delay
   `CONFIG_LIBUKLOCKSTAT_DUMP_DELAY_SEC`): a kernel thread sleeps past
   the benchmark, dumps, and parks. Works when the guest yields.
2. **Cooperative poll hook** (`uk_lockstat_poll()`): ukschedcoop does
   not preempt threads, so a `main()` that never yields **starves the
   dump thread forever** — a stock busy-poll guest prints no report at
   all. Instead, call `uk_lockstat_poll()` from the application poll
   loop:

   ```c
   while (running) {
           poll_work();
           uk_lockstat_poll(); /* one-shot dump at the same DUMP_DELAY
                                  deadline; cheap, non-blocking, call
                                  every iteration */
   }
   ```

   It fires the same one-shot dump (the thread and the hook race-safe
   on a single exchange flag; whichever reaches the deadline first
   prints). With `CONFIG_LIBUKLOCKSTAT_DUMP=n` there is no deadline and
   the hook is a no-op; set `DUMP_DELAY_SEC` shorter than the guest's
   lifetime.

`uk_lockstat_dump()` can also be called directly (e.g. from a uktest).

## Tests

- `lib/uklockstat/tests/` (`CONFIG_APPLOCKSTATTEST`): the deterministic
  four-CPU counter test app — pins one worker per CPU, drives exactly
  200000 acquires / 100000 failed on an idle family, checks the deltas
  byte-exact, plus probe-path and TSC-clamp checks; prints
  `lockstat-test: VERDICT=PASS|FAIL`.
- `CONFIG_LIBUKLOCKSTAT_TEST`: a uktest suite checking the TSC-delta
  clamp on synthetic negative deltas (skew cannot be injected honestly),
  id bounds, and clamped-delta accumulation.

[Ticket afeafc9837, Ticket e3952f3330]