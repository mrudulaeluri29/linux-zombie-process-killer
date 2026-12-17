# Zombie process killer (kernel module)

A Linux kernel module that finds zombie processes owned by one user and
gets them reaped, using a bounded buffer shared by producer and consumer
kernel threads.

Built for CSE 330 Operating Systems at Arizona State University.

## Why

A zombie is a process that has exited but whose parent never called
`wait()`. It keeps its PID and process-table entry until it is reaped. A
buggy parent that never reaps its children can exhaust the PID space.
Killing that parent re-parents its zombies to init (or the nearest
subreaper), which reaps them at once. The module does this inside the
kernel, and is an exercise in the classic bounded-buffer
producer-consumer problem with real kernel objects.

## Usage

```sh
insmod producer_consumer.ko prod=1 cons=4 size=16 uid=1500
dmesg | grep -E 'Producer|Consumer'
rmmod producer_consumer
```

| Parameter | Default | Meaning |
|-----------|---------|---------|
| `prod` | 1 | Producer threads (at least 1) |
| `cons` | 0 | Consumer threads (at least 1, so it must be given) |
| `size` | 0 | Buffer slots (at least 1, so it must be given) |
| `uid`  | 0 | User whose zombies are cleaned up |

Invalid values make `insmod` fail with `EINVAL`. Log lines keep the
original format:

```
[Producer-1] has produced a zombie process with pid 1234 and parent pid 1200
[Consumer-3] has consumed a zombie process with pid 1234 and parent pid 1200
```

## Design

```mermaid
flowchart LR
    subgraph Producers["prod producer threads (PIDs split by pid % prod)"]
        S["Scan the task list under rcu_read_lock()<br/>zombie? owned by uid? not queued yet?<br/>get_task_struct()"]
    end
    S -->|"after rcu_read_unlock():<br/>record PID in xarray, then enqueue<br/>(waits while full)"| B[["Bounded buffer<br/>size slots, spinlock,<br/>wait queues not_full / not_empty"]]
    B -->|"dequeue (waits while empty)"| C
    subgraph Consumers["cons consumer threads"]
        C["Still a zombie?<br/>parent not init, not a kernel thread,<br/>owned by uid?<br/>SIGKILL parent, put_task_struct()"]
    end
    C -.->|"parent dies, zombie is re-parented<br/>and reaped"| R(("reaped"))
```

- **References.** Each zombie in the buffer holds a `task_struct`
  reference taken while the task list was walked under RCU; the consumer
  drops it. The consumer reads the parent under RCU and holds a reference
  to it while signalling, so neither task can be freed under the module.
- **No sleeping under RCU.** Producers collect up to 256 candidates under
  `rcu_read_lock()` and only queue them (which can sleep) after unlocking.
- **No duplicates.** An xarray maps each queued PID to its task, holding a
  reference. A zombie is queued again only if the PID now belongs to a
  different task; entries are dropped once the task has been released.
- **Stopping.** All waits are `wait_event_interruptible()` with
  `kthread_should_stop()` in the condition, so `rmmod` stops producers
  first, then consumers, and then drops every reference still held.
- **Safety rule.** A consumer never signals init (PID 1), a kernel thread,
  or a parent not owned by `uid`. The original signalled any parent.
- **Producers.** A full batch means more zombies may be waiting, so the
  producer scans again at once; otherwise it sleeps 250 ms.

## Build and test in a VM (one command)

```sh
tests/vm-test.sh          # build the debug kernel, boot it, run the tests
tests/vm-test.sh bench    # build a kernel without debugging, time reaping
```

Needs a Linux host (or WSL2/Docker with `/dev/kvm`) with the kernel build
tools, `qemu-system-x86_64` and
[virtme-ng](https://github.com/arighi/virtme-ng). The first run downloads
and builds Linux 7.3.9 into `.kernel/` (`tests/build-kernel.sh`); later
runs reuse it. `KDIR=/path/to/tree` selects another built kernel. To build
the module alone against the running kernel: `make`.

The test kernel has KASAN, lockdep (`PROVE_LOCKING`, `PROVE_RCU`),
`DEBUG_ATOMIC_SLEEP` and kmemleak. Inside the VM, `tests/run-tests.sh` uses
`tests/mkzombies`, which makes N zombies owned by test user 1500 (each with
its own parent that never waits), becomes their subreaper, loads the module
and reaps each zombie as its parent dies. It checks:

- every consumer count 1, 2, 4, 8 with buffer sizes 1, 4, 64 (12 runs of
  200 zombies): every zombie reaped, none consumed twice, `rmmod`
  completes;
- `rmmod` while 500 zombies are still queued and the producer is blocked on
  a full buffer;
- loading and unloading with 2 producers and nothing to do;
- zombies whose parents are root are left alone;
- `prod=0`, `cons=0`, `size=0` and negative values are refused;
- no kmemleak leaks and no KASAN, lockdep, RCU, atomic-sleep, `BUG`,
  `WARNING` or hung-task report in the kernel log.

## Results

Measured on a laptop with an Intel Core Ultra 7 155H, inside Docker Desktop (WSL2, with KVM); the guest runs Linux 7.3.9 with 4 vCPUs and 2 GiB of RAM under QEMU 8.2.2 and virtme-ng 1.42; modules and tests built with GCC 13.3. Raw logs are in [`results/`](results).

### Tests

| Code | Checks passed | Kernel reports | Command |
|------|---------------|----------------|---------|
| Original code, run 1 | 38 of 46 | 0 | `git checkout 6bf21a7 -- producer_consumer.c && tests/vm-test.sh` ([log](results/tests-original-run1.log)) |
| Original code, run 2 | 40 of 46 | 0 | same command ([log](results/tests-original-run2.log)) |
| Fixed (this version) | 46 of 46 | 0 | `tests/vm-test.sh` ([log](results/tests-fixed.log)) |

The original code is timing-dependent: the double-consumption failures
showed up in run 1 but not in run 2. "Kernel reports" counts KASAN,
lockdep, RCU, atomic-sleep, `BUG`, `WARNING` and hung-task messages. After
running the original code, `git checkout HEAD -- .` restores this version.

### Time to reap

`tests/vm-test.sh bench` (`tests/run-bench.sh` in the VM): time from
`insmod` until the last zombie is reaped, measured by `tests/mkzombies`;
`prod=1`, `size=16`; three runs, median shown. Kernel without debugging
options, VM with 4 vCPUs.

| Zombies | 1 consumer | 2 consumers | 4 consumers | 8 consumers |
|---------|-----------|-------------|-------------|-------------|
| 100   | 53.1  | 51.4 | 53.9 | 83.1 |
| 1,000 | 136.7 | 88.0 | 77.0 | 74.4 |

Times are in milliseconds. The spread between runs is large (for example
1,000 zombies with 4 consumers took 69.0, 77.0 and 186.7 ms), so read
these as rough figures; every run is in the [log](results/bench.log).
With 100 zombies one consumer keeps up and more consumers do not help.
With 1,000, going from 1 to 2 consumers saves about a third of the time,
and more than 4 gives little further benefit in a 4-vCPU guest. Part of each time is
the parents' own exit and the reaping by `mkzombies`, which do not depend
on the consumer count.

## Bugs found and fixed

| Bug | How it showed up | Fix |
|-----|------------------|-----|
| The task list was walked without `rcu_read_lock()`, and raw `task_struct` pointers were queued with no reference, so a zombie reaped while queued left a dangling pointer that the consumer then dereferenced (also `->parent` and `->cred` read without protection) | Code review. Not caught at run time: neither the test matrix nor extra stress runs produced a KASAN or RCU report, so the window is narrow, but nothing prevented it | Walk under RCU, `get_task_struct()` on each queued zombie, `put_task_struct()` in the consumer; parent read under RCU and pinned while signalled; nothing sleeps inside the RCU section (candidates are collected first, then queued) |
| The same zombie was queued again on every 250 ms scan until it was reaped | Run 1: 27 of 200 zombies consumed more than once (test 17) | Queued PIDs tracked in an xarray (with the task, so a reused PID is recognised) |
| Any parent was killed, whoever owned it: root processes, and in principle init or a kernel thread | Test 38: a root parent was killed. Run 1, test 16: a zombie re-parented to the root test harness was queued again and the harness itself was killed | Never signal init, a kernel thread, or a parent not owned by `uid` |
| `size=0` accepted (the producer then computes `% 0`), as were `cons=0`, `prod=0` and negative values; `prod` was otherwise ignored | Tests 40–44 | Reject with `EINVAL`; start `prod` producers, splitting PIDs between them |
| Allocations and `kthread_run` never checked; nothing cleaned up on failure | Code review | Every result checked; threads already started are stopped and memory freed |
| Consumers blocked in `down_interruptible()`, which `kthread_stop()` alone does not normally wake | Expected to hang `rmmod`, but it did not hang on Linux 7.3.9 (tests 37 and the per-run unload checks passed for the original too): `kthread_stop()` sets `TIF_NOTIFY_SIGNAL`, which makes the interruptible wait return | Wait queues whose conditions include `kthread_should_stop()`, so unload does not rely on that detail; references still held are dropped at unload |
| Kernel coding style (declaration after statement, no `MODULE_DESCRIPTION`) | `checkpatch.pl`, modpost warning | Clean: no errors or warnings (also with `--strict`) |

## Continuous integration

[`.github/workflows/ci.yml`](.github/workflows/ci.yml) runs two jobs on every push:

- **build** compiles the module against Linux 6.12.122 and 6.18.68 (LTS
  kernels; configured but unbuilt trees, so it checks compilation only)
  and fails on any compiler warning.
- **vm-test** builds the Linux 7.3.9 debug kernel (cached between runs),
  runs `checkpatch.pl`, boots the kernel with virtme-ng under KVM on the
  GitHub runner, runs the full test suite inside the VM and fails unless
  it ends with `RESULT: PASS`. The VM log is kept as a run artifact.

The benchmark is not run in CI: timings on shared runners are too noisy to
compare.

## Safety

- The module kills processes. Load it only in a VM or a disposable test
  machine, with `uid` set to a dedicated test user.
- It never signals init, kernel threads or processes of other users, but
  any process of the target user that has an un-reaped child can be
  killed.
- The tests run as root inside the VM only; they create processes as uid
  1500 and need no real user account.

## Files

| File | What |
|------|------|
| `producer_consumer.c` | The module |
| `tests/mkzombies.c` | Makes N zombies, loads the module, times the reaping |
| `tests/run-tests.sh`, `tests/run-bench.sh` | Run inside the VM |
| `tests/vm-test.sh`, `tests/build-kernel.sh` | Build the kernel and run everything in a VM |
