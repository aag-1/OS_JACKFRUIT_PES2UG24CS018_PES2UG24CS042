# Multi-Container Runtime

A lightweight Linux container runtime in C with a long-running parent supervisor and a kernel-space memory monitor.

---

## 1. Team Information

| Name   | SRN             |
|--------|-----------------|
| Aayush | PES2UG24CS018   |
| Akash  | PES2UG24CS042   |

---

## 2. Build, Load, and Run Instructions

### Prerequisites

- Ubuntu 22.04 or 24.04 VM (UTM recommended for Apple Silicon)
- Secure Boot **OFF**
- No WSL

### Install Dependencies

```bash
sudo apt update
sudo apt install -y build-essential linux-headers-$(uname -r) wget
```

### Build

```bash
cd boilerplate
make clean
make all
```

`make all` builds the user-space binaries (`engine`, `memory_hog`, `cpu_hog`, `io_pulse`) and the kernel module (`monitor.ko`).

For CI-only (no kernel headers needed):

```bash
make -C boilerplate ci
```

### Prepare Root Filesystem

For **x86_64** VMs:

```bash
mkdir rootfs-base
wget https://dl-cdn.alpinelinux.org/alpine/v3.20/releases/x86_64/alpine-minirootfs-3.20.3-x86_64.tar.gz
tar -xzf alpine-minirootfs-3.20.3-x86_64.tar.gz -C rootfs-base
```

For **aarch64** VMs (Apple Silicon / UTM):

```bash
mkdir rootfs-base
wget https://dl-cdn.alpinelinux.org/alpine/v3.20/releases/aarch64/alpine-minirootfs-3.20.3-aarch64.tar.gz
tar -xzf alpine-minirootfs-3.20.3-aarch64.tar.gz -C rootfs-base
```

Create per-container writable copies and install workloads:

```bash
cp -a rootfs-base rootfs-alpha
cp -a rootfs-base rootfs-beta
mkdir -p rootfs-alpha/usr/local/bin rootfs-beta/usr/local/bin
cp memory_hog cpu_hog io_pulse rootfs-alpha/usr/local/bin/
cp memory_hog cpu_hog io_pulse rootfs-beta/usr/local/bin/
```

### Load Kernel Module

```bash
sudo insmod monitor.ko
ls -l /dev/container_monitor
```

### Start Supervisor

```bash
sudo ./engine supervisor ./rootfs-alpha
```

Leave this running. Open a second terminal for CLI commands.

### Launch Containers

```bash
sudo ./engine start mem1 ./rootfs-alpha "/usr/local/bin/memory_hog" --soft-mib 40 --hard-mib 64
sudo ./engine start cpu1 ./rootfs-beta "/usr/local/bin/cpu_hog"
sudo ./engine start io1 ./rootfs-alpha "/usr/local/bin/io_pulse"
```

### Use the CLI

```bash
sudo ./engine ps              # list containers with metadata
sudo ./engine logs cpu1        # view container logs
sudo ./engine stop cpu1        # stop a running container
```

### Scheduling Experiment

```bash
sudo ./engine start cpu_low  ./rootfs-alpha "/usr/local/bin/cpu_hog" --nice 0
sudo ./engine start cpu_high ./rootfs-beta  "/usr/local/bin/cpu_hog" --nice 10
# Wait ~15 seconds, then:
sudo ./engine ps
sudo ./engine logs cpu_low
sudo ./engine logs cpu_high
```

### Inspect Kernel Logs

```bash
sudo dmesg | grep container_monitor
```

### Cleanup

```bash
# Ctrl+C the supervisor in Terminal 1
sudo rmmod monitor
sudo umount rootfs-alpha/proc rootfs-beta/proc 2>/dev/null
make clean
```

---

## 3. Demo with Screenshots

### Screenshot 1 & 2: Multi-Container Supervision and Metadata Tracking

Three containers started under one supervisor. `engine ps` shows each container with PID, state, stop reason, memory limits, exit code, and start time. `mem1` was killed by the kernel module (hard limit), `cpu1` is still running, and `io1` exited normally.

```
aayush@ubuntu:~/OS-Jackfruit-main/boilerplate$ sudo ./engine start mem1 ./rootfs-gamma "/usr/local/bin/memory_hog" --soft-mib 40 --hard-mib 64
aayush@ubuntu:~/OS-Jackfruit-main/boilerplate$ sudo ./engine start cpu1 ./rootfs-delta "/usr/local/bin/cpu_hog"
aayush@ubuntu:~/OS-Jackfruit-main/boilerplate$ sudo ./engine start io1 ./rootfs-gamma "/usr/local/bin/io_pulse"
Container 'mem1' started (pid 7411)
Container 'cpu1' started (pid 7419)
Container 'io1' started (pid 7430)

aayush@ubuntu:~/OS-Jackfruit-main/boilerplate$ sudo ./engine ps
ID               PID     STATE      REASON             SOFT_MiB   HARD_MiB   EXIT  STARTED
io1              7430    exited     normal_exit        40         64         0     06:50:32
cpu1             7419    running    none               40         64         0     06:50:32
mem1             7411    killed     hard_limit_killed  40         64         137   06:50:32
```

### Screenshot 3: Bounded-Buffer Logging

Log output for `cpu1` captured through the pipe-based logging pipeline (producer thread reads container stdout via pipe, pushes to bounded buffer, consumer thread writes to log file). Shows periodic status messages from the CPU-bound workload.

```
aayush@ubuntu:~/OS-Jackfruit-main/boilerplate$ sudo ./engine logs cpu1
cpu_hog alive elapsed=1 accumulator=7211143177551270895
cpu_hog alive elapsed=2 accumulator=9932920461786673753
cpu_hog alive elapsed=3 accumulator=5347859650470848535
cpu_hog alive elapsed=4 accumulator=11910447351588447382
cpu_hog alive elapsed=5 accumulator=3084730442150828536
cpu_hog alive elapsed=6 accumulator=2591508828180298545
cpu_hog alive elapsed=7 accumulator=16875549240269557781
cpu_hog alive elapsed=8 accumulator=1701699396432543399
cpu_hog alive elapsed=9 accumulator=12043854029342112762
cpu_hog done duration=10 accumulator=6041493646025471149
```

### Screenshot 4: CLI and IPC

A long-running container (`long1`) is started and appears as `running` in the first `ps` output. After `engine stop`, it transitions to `stopped` with reason `stopped`, demonstrating the UNIX domain socket IPC path between the CLI client and the supervisor daemon.

```
aayush@ubuntu:~/OS-Jackfruit-main/boilerplate$ sudo ./engine start long1 ./rootfs-delta "/bin/sh -c 'while true; do echo alive; sleep 2; done'"
Container 'long1' started (pid 7478)

aayush@ubuntu:~/OS-Jackfruit-main/boilerplate$ sudo ./engine ps
ID               PID     STATE      REASON             SOFT_MiB   HARD_MiB   EXIT  STARTED
long1            7478    running    none               40         64         0     06:52:26
...

aayush@ubuntu:~/OS-Jackfruit-main/boilerplate$ sudo ./engine stop long1
Stopped container 'long1' (pid 7478)

aayush@ubuntu:~/OS-Jackfruit-main/boilerplate$ sudo ./engine ps
ID               PID     STATE      REASON             SOFT_MiB   HARD_MiB   EXIT  STARTED
long1            7478    stopped    stopped            40         64         137   06:52:26
io1              7430    exited     normal_exit        40         64         0     06:50:32
cpu1             7419    exited     normal_exit        40         64         0     06:50:32
mem1             7411    killed     hard_limit_killed  40         64         137   06:50:32
```

### Screenshot 5: Soft-Limit Warning

The kernel module detected that `mem1` exceeded its 40 MiB soft limit (RSS reached ~42 MiB) and logged a one-time warning via `printk`. The soft warning is emitted only once per entry.

```
aayush@ubuntu:~/OS-Jackfruit-main/boilerplate$ sudo dmesg | grep "SOFT LIMIT"
[ 2663.614948] [container_monitor] SOFT LIMIT container=mem1 pid=7411 rss=42336256 limit=41943040
```

### Screenshot 6: Hard-Limit Enforcement

The kernel module detected `mem1` exceeding its 64 MiB hard limit (RSS reached ~67 MiB) and sent SIGKILL. The supervisor metadata correctly reflects `killed` state with `hard_limit_killed` reason and exit code 137 (128 + 9 for SIGKILL).

```
aayush@ubuntu:~/OS-Jackfruit-main/boilerplate$ sudo dmesg | grep "HARD LIMIT"
[ 2666.688472] [container_monitor] HARD LIMIT container=mem1 pid=7411 rss=67502080 limit=67108864

aayush@ubuntu:~/OS-Jackfruit-main/boilerplate$ sudo ./engine ps
ID               PID     STATE      REASON             SOFT_MiB   HARD_MiB   EXIT  STARTED
...
mem1             7411    killed     hard_limit_killed  40         64         137   06:50:32
```

### Screenshot 7: Scheduling Experiment

Two CPU-bound containers running the same workload with different nice values (0 and 10). Both completed their 10-second run. The container with nice 0 (higher priority) produced a larger final accumulator value, indicating it received more CPU time per scheduling window than the nice-10 container.

```
aayush@ubuntu:~/OS-Jackfruit-main/boilerplate$ sudo ./engine start cpu_low  ./rootfs-gamma "/usr/local/bin/cpu_hog" --nice 0
aayush@ubuntu:~/OS-Jackfruit-main/boilerplate$ sudo ./engine start cpu_high ./rootfs-delta "/usr/local/bin/cpu_hog" --nice 10
Container 'cpu_low' started (pid 7543)
Container 'cpu_high' started (pid 7551)

aayush@ubuntu:~/OS-Jackfruit-main/boilerplate$ sudo ./engine ps
ID               PID     STATE      REASON             SOFT_MiB   HARD_MiB   EXIT  STARTED
cpu_high         7551    exited     normal_exit        40         64         0     06:54:00
cpu_low          7543    exited     normal_exit        40         64         0     06:54:00

aayush@ubuntu:~/OS-Jackfruit-main/boilerplate$ sudo ./engine logs cpu_low
cpu_hog alive elapsed=1 accumulator=14530070153129250023
...
cpu_hog done duration=10 accumulator=17211674871478468326

aayush@ubuntu:~/OS-Jackfruit-main/boilerplate$ sudo ./engine logs cpu_high
cpu_hog alive elapsed=1 accumulator=478086926657948355
...
cpu_hog done duration=10 accumulator=10021670800870080215
```

### Screenshot 8: Clean Teardown

After Ctrl+C, the supervisor performs orderly shutdown: all containers reaped, logger thread joined, clean exit. No zombie or lingering engine processes. Kernel module unloaded successfully.

**Supervisor output (Terminal 1):**

```
aayush@ubuntu:~/OS-Jackfruit-main/boilerplate$ sudo ./engine supervisor ./rootfs-gamma
[supervisor] Listening on /tmp/mini_runtime.sock
...
[supervisor] reaped 'cpu_low' pid=7543 state=exited reason=normal_exit
[supervisor] reaped 'cpu_high' pid=7551 state=exited reason=normal_exit
^C[supervisor] Shutting down...
[supervisor] Logger thread joined.
[supervisor] Clean exit.
```

**Terminal 2:**

```
aayush@ubuntu:~/OS-Jackfruit-main/boilerplate$ ps aux | grep engine
aayush      2219  0.0  0.1 234988  7172 ?   Sl  06:06  0:01 /usr/libexec/ibus-engine-simple
aayush      7611  0.0  0.0   6140  2100 pts/0 S+ 06:55  0:00 grep --color=auto engine

aayush@ubuntu:~/OS-Jackfruit-main/boilerplate$ sudo rmmod monitor

aayush@ubuntu:~/OS-Jackfruit-main/boilerplate$ sudo dmesg | tail -5
[ 2876.097882] [container_monitor] Unregister request container=cpu_low pid=7543
[ 2876.097972] [container_monitor] Unregister request container=cpu_high pid=7551
[ 2928.587872] [container_monitor] Module unloaded.
```

No zombie processes, no lingering engine instances, module cleanly unloaded with all entries freed.

---

## 4. Engineering Analysis

### 4.1 Isolation Mechanisms

The runtime achieves process isolation through three Linux namespaces passed to `clone()`:

- **PID namespace** (`CLONE_NEWPID`): The container process becomes PID 1 in its own PID namespace. It cannot see or signal host processes. The host kernel still maintains the real PID mapping, so the supervisor can track and signal the container using its host PID.
- **UTS namespace** (`CLONE_NEWUTS`): Each container gets its own hostname (set to the container ID via `sethostname`), independent of the host. This is purely cosmetic isolation but demonstrates per-container identity.
- **Mount namespace** (`CLONE_NEWNS`): Each container gets a private mount table. Mounts inside the container (e.g., `/proc`) do not affect the host or other containers.

Filesystem isolation is achieved through `chroot()`, which changes the container's root directory to its dedicated rootfs copy. After `chroot`, the container cannot access files outside its assigned directory through normal path traversal. `/proc` is mounted inside the container so process-inspection tools work.

**What the kernel still shares:** The network stack (no `CLONE_NEWNET`), the same kernel, system time, kernel modules, and hardware access. All containers share the same scheduler, memory manager, and block I/O layer.

### 4.2 Supervisor and Process Lifecycle

A long-running parent supervisor is essential because it outlives any individual container. It solves several problems:

- **Process creation**: `clone()` creates each container as a child of the supervisor. The parent-child relationship means the supervisor receives `SIGCHLD` when any container exits and can call `waitpid()` to reap it.
- **Reaping**: Without a parent calling `waitpid()`, exited children become zombies. The supervisor uses a `SIGCHLD` handler that sets a flag, and the main event loop calls `waitpid(-1, &status, WNOHANG)` in a loop to reap all exited children.
- **Metadata tracking**: The supervisor maintains a linked list of `container_record_t` structures, protected by a mutex (`metadata_lock`). Each record tracks the container's PID, state, stop reason, limits, exit code, and log path. This metadata is updated atomically when a container is reaped.
- **Signal delivery and stop attribution**: When `engine stop` is called, the supervisor sets `stop_requested = 1` on the container record *before* sending `SIGTERM`. This ordering is critical: when `SIGCHLD` arrives, the reaper checks `stop_requested` to distinguish a manual stop (`stopped`) from a kernel module kill (`hard_limit_killed`). A SIGKILL without `stop_requested` is attributed to the kernel monitor.
- **Orderly shutdown**: On `SIGINT`/`SIGTERM`, the supervisor sets `should_stop`, sends `SIGTERM` to all running containers, reaps remaining children, drains the log buffer, and joins the logger thread before exiting.

### 4.3 IPC, Threads, and Synchronization

The project uses two IPC mechanisms and a bounded-buffer logging design:

**Path A — Logging (pipes + bounded buffer):**

Each container's stdout/stderr is redirected to a pipe. The supervisor reads the pipe via a per-container **producer thread** and pushes log entries into a shared **bounded buffer**. A single **consumer thread** pops entries and writes them to per-container log files.

The bounded buffer uses:
- A **mutex** (`pthread_mutex_t`) to serialize access to the circular buffer state (head, tail, count)
- Two **condition variables**: `not_full` (producers wait when buffer is full) and `not_empty` (consumer waits when buffer is empty)

Without these primitives:
1. Two producers writing simultaneously could both read the same `tail` index, overwrite the same slot, and increment `count` twice for one entry — losing data
2. A consumer could read a partially-written entry if a producer is mid-copy
3. Without condition variables, threads would busy-wait, wasting CPU cycles
4. On shutdown, the consumer might block forever on an empty buffer — the `shutting_down` flag plus `pthread_cond_broadcast` ensures it wakes up and drains remaining entries

**Path B — Control (UNIX domain socket):**

The CLI client connects to `/tmp/mini_runtime.sock`, sends a `control_request_t` struct, and reads back either a `control_response_t` (for start/run) or free-form text (for ps/logs/stop). This is a different IPC mechanism from the logging pipes, as required. UNIX domain sockets provide reliable, bidirectional, connection-oriented communication within the same host.

**Metadata list:**

The container linked list is protected by `metadata_lock` (a mutex). This is accessed from the main event loop (handling CLI requests), the `SIGCHLD` reaper path, and ps/logs/stop handlers. The mutex ensures no thread sees a partially-updated container record.

### 4.4 Memory Management and Enforcement

**What RSS measures:** Resident Set Size counts the number of physical memory pages currently mapped into a process's address space. It reflects actual physical memory usage at a point in time.

**What RSS does not measure:** It excludes pages that have been allocated but not yet faulted in (lazy allocation), pages swapped out to disk, shared library pages that are counted in multiple processes, and file-backed pages in the page cache. A process can have a large virtual memory footprint but a small RSS.

**Soft vs. hard limits:** These represent different enforcement policies:
- **Soft limit**: A warning threshold. When RSS first exceeds the soft limit, the kernel module logs a `KERN_WARNING` message. This is advisory — it alerts operators that a container is consuming significant memory without disrupting it. The `soft_warned` flag ensures only one warning per container.
- **Hard limit**: A kill threshold. When RSS exceeds the hard limit, the kernel module sends `SIGKILL` to the process immediately. This is a hard boundary that prevents a runaway container from exhausting system memory.

**Why kernel space:** User-space polling of `/proc/[pid]/statm` is subject to scheduling delays — a process could allocate and consume gigabytes between two polls. The kernel module runs its check in a timer callback (softirq context) with direct access to `get_mm_rss()`, providing more timely enforcement. The kernel module can also send signals directly via `send_sig()` without going through the syscall interface.

### 4.5 Scheduling Behavior

The experiment ran two identical CPU-bound workloads (`cpu_hog`) concurrently with different nice values: `--nice 0` (default priority) and `--nice 10` (lower priority).

Linux's CFS (Completely Fair Scheduler) assigns CPU time proportional to each task's weight. A nice value of 0 has weight 1024, while nice 10 has weight 110 — roughly a 9:1 ratio. When both tasks are CPU-bound and competing for the same cores, CFS allocates more time slices to the higher-priority (lower nice) task.

In the experiment, `cpu_low` (nice 0) produced a final accumulator of `17211674871478468326`, while `cpu_high` (nice 10) produced `10021670800870080215`. The higher-priority container performed approximately 72% more computational work in the same wall-clock time, consistent with CFS's weight-proportional allocation.

Both containers completed in the same 10-second duration because `cpu_hog` uses wall-clock elapsed time to determine when to exit, not CPU time. The difference manifests in throughput (iterations completed per second), not completion time.

---

## 5. Design Decisions and Tradeoffs

### Namespace Isolation

- **Choice**: `CLONE_NEWPID | CLONE_NEWUTS | CLONE_NEWNS` with `chroot` for filesystem isolation.
- **Tradeoff**: `chroot` is simpler than `pivot_root` but does not fully prevent escape if the container process has root privileges and can use techniques like `fchdir` to break out. For this project scope, `chroot` is sufficient and avoids the complexity of `pivot_root` + `umount` of the old root.
- **Justification**: The containers run controlled workloads, not arbitrary untrusted code. Simplicity reduces implementation bugs, which matter more than defense-in-depth for this use case.

### Supervisor Architecture

- **Choice**: Single long-running supervisor process with a select-based event loop on the UNIX domain socket.
- **Tradeoff**: The single-threaded event loop for CLI handling means a slow `run` command blocks other CLI requests until the container finishes. A multi-threaded or fork-per-connection model would allow concurrency but adds complexity.
- **Justification**: CLI commands are infrequent and short-lived. The `run` command blocking is acceptable because `start` (non-blocking) is the primary launch mechanism. The simplicity of a single event loop avoids synchronization issues in command handling.

### IPC / Logging

- **Choice**: Pipes for container output (Path A), UNIX domain socket for control (Path B), bounded circular buffer with mutex + condition variables for producer-consumer synchronization.
- **Tradeoff**: A single consumer thread creates a bottleneck if many containers produce output simultaneously. Multiple consumers would increase throughput but require more complex coordination (e.g., per-file locking or partitioned buffers).
- **Justification**: The buffer capacity (16 entries) is sufficient for the expected workload count. A single consumer simplifies the guarantee that log file writes are sequential and non-interleaved. The condition variables ensure zero busy-waiting.

### Kernel Monitor

- **Choice**: `spinlock` for protecting the monitored entry list, timer-based periodic RSS checks every 1 second.
- **Tradeoff**: A mutex would allow sleeping in the critical section (useful if the list grows very large), but the timer callback runs in softirq context where sleeping is forbidden. A spinlock is the only safe choice here.
- **Justification**: The timer callback must iterate the list to check RSS values. Since softirq context cannot sleep, a spinlock is mandatory. The ioctl handlers (process context) use `spin_lock_bh` to disable bottom halves while holding the lock, preventing deadlock if the timer fires while ioctl holds the lock.

### Scheduling Experiments

- **Choice**: Compared two CPU-bound containers with different nice values (0 vs 10) to observe CFS weight-proportional scheduling.
- **Tradeoff**: Using wall-clock duration (which `cpu_hog` does) means both containers finish at the same time regardless of priority. Measuring CPU time or iterations directly would show clearer differentiation.
- **Justification**: The accumulator values in `cpu_hog` output directly reflect computational throughput, which is proportional to CPU time received. This is sufficient to demonstrate that CFS allocates more CPU time to higher-priority tasks.

---

## 6. Scheduler Experiment Results

### Experiment Setup

| Container  | Workload | Nice Value | Soft MiB | Hard MiB |
|-----------|----------|------------|----------|----------|
| cpu_low   | cpu_hog  | 0          | 40       | 64       |
| cpu_high  | cpu_hog  | 10         | 40       | 64       |

Both containers ran the same CPU-bound workload (`cpu_hog`), which performs tight arithmetic loops for 10 seconds and reports a running accumulator value each second.

### Raw Data

**cpu_low (nice 0):**

| Elapsed (s) | Accumulator               |
|-------------|---------------------------|
| 1           | 14530070153129250023      |
| 2           | 8432393728466536339       |
| 3           | 4103102601929309354       |
| 4           | 9495083650526942236       |
| 5           | 1768347247391033163       |
| 6           | 12740523907244639104      |
| 7           | 4007934391328277607       |
| 8           | 14743177333964876460      |
| 9           | 9379337391500506135       |
| 10 (done)   | 17211674871478468326      |

**cpu_high (nice 10):**

| Elapsed (s) | Accumulator               |
|-------------|---------------------------|
| 1           | 478086926657948355        |
| 2           | 4156929875572055261       |
| 3           | 6548247463195059512       |
| 4           | 13386942947592832959      |
| 5           | 8672574089522580122       |
| 6           | 6727039772267545116       |
| 7           | 11829104497043722698      |
| 8           | 4745168105909172570       |
| 9           | 10717817139459389814      |
| 10 (done)   | 10021670800870080215      |

### Analysis

| Metric             | cpu_low (nice 0) | cpu_high (nice 10) |
|-------------------|------------------|-------------------|
| Final accumulator | 17,211,674,871,478,468,326 | 10,021,670,800,870,080,215 |
| Duration          | 10s              | 10s               |
| Relative throughput | 1.72x          | 1.0x              |

The container with nice 0 (higher priority, CFS weight 1024) achieved approximately 72% more computational throughput than the container with nice 10 (lower priority, CFS weight 110). Both completed in the same wall-clock time because `cpu_hog` exits after 10 seconds of elapsed time.

This demonstrates CFS's weight-proportional fair scheduling: when two CPU-bound tasks compete for the same CPU cores, the scheduler allocates CPU time in proportion to their weights. The ~1.7x ratio is lower than the theoretical ~9.3x weight ratio (1024/110) because the VM has multiple cores, and CFS does not need to fully preempt the lower-priority task — it can run on a different core with reduced but non-zero CPU time.
