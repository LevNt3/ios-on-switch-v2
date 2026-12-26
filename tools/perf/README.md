# perf

Turns one session on the device into a report on what was slow and why: frame pacing per scenario, every missed frame
with its timeline and the stage that lost the period, CPU (including the background floor and per-window kprof hot
spots), GPU, state creations and compiles, page-ins, shared-cache unnests, hangs and the stacks in the crash folder.
It reads a debug boot's lines and Apple's own signposts. Pass and fail verdicts stay in `tools/devicerun`.

```sh
bazel run //tools/perf -- pull "$HOME/Library/Application Support/switch-ios/sessions"   # Switch plugged in
bazel run //tools/perf -- pull --no-crashes --exact-age --age 60 "$PWD/sessions"       # fast log-only pull
bazel run //tools/perf -- report "$PWD/boot.logarchive" --crashes "$PWD/crash" --out "$PWD/report.txt"
bazel run //tools/perf -- report "$PWD/boot.logarchive" --crashes "$PWD/crash" --dsc "$PWD/dsc.tsv"
bazel run //tools/perf -- hitches "$PWD/crash/Switch-recorder-15.rec" --build 24B119
bazel run //tools/perf -- trace "$PWD/crash/Switch-recorder-15.rec" --out "$PWD/trace.json.gz" --build 24B119
bazel run //tools/perf -- live switcher-scroll --out "$PWD/live" --period-us 1000
bazel run //tools/perf -- symbols --build 24B119 --dsc /path/to/dyld_shared_cache_arm64e
bazel run //tools/perf -- symbols --kernel /path/to/kernel.macho
```

`pull` makes a dated folder holding `boot.logarchive`, `crash/` and `report.txt`. `bazel run` changes into the runfiles
tree, so give absolute paths. From the repository root, `python3 -m tools.perf.perf` takes the same arguments and needs
nothing built. A 270 MB archive takes about 10 s.

## Reading it

A window is a HW Test test (its result line less its `ms=`), an app launch (FrontBoard's ask to the scene's content
turning ready), a touch run, a hang or a mark. Each section is read per window, and each launch, hang or test dossier
includes `SwitchKprof` hot spots, `SwitchSched page-ins` (by process and file) and `SwitchUnnest` shared-cache unnests
when those lines are present.

The stage that lost a period is the first point of the present's chain past the frame end it was due at: the render
thread's wake, its first GPU submission, its swap, the display queue, the GPU's completion, then the flip. The longest
stage would mislead, because a late frame spends most of a period waiting for the next scanout. Presents these lines
cannot place get their own rows and are never counted as lost. An unanchored present had no frame end before it, because
the display was idle. A gap before it means the present kept its own chain but the frame before it never showed. When
the render thread waited, it spent half a period or more in one block before its swap, waiting for the app's commit or
for a server rather than recording.

A cycle line means the late presents of a window keep to a timer's period, so something periodic is behind them.

The stalled-frames section reads Apple's FrameUpdate, UpdateSequence and Commit signposts, which fire only for stalled
frames and slow commits. For each burst of stalled frames, and each press, mark, launch and test, it gives the
compositor's wait before render, render span, GPU span and passes beside each app's update cycles and commits. The pass
count is args2's bits 32 to 47. It tracks pass_cost, but which Core Animation count it is has not been confirmed.

The host1x section gives each channel's share of host1x's clocked time spent waiting on a syncpoint, from the channel's
own stall counter. A channel runs its jobs in order, so one wait sits inside the time of every job queued behind it
while the counter counts it once. The share is never subtracted from an engine's job time.

## Symbols

Shared-cache addresses in dumps, stackshots, `SwitchKprof` and `SwitchUnnest` are unslid, so one table per IPSW build
names them without keeping a shared cache on disk. `symbols` writes `dsc.tsv` (image ranges) and
`dsc-functions.tsv.gz` (every code symbol) with `ipsw dyld`, and per-binary `.tsv` tables with `nm`, into
`~/Library/Application Support/switch-ios/symbols/<build>/`. The first lookup that needs the function table
writes an index beside it (`dsc-functions.idx`; 130 MiB and 11 s for 24B119), and later lookups use the index instead
of loading the table. `report` loads that directory when it knows the build (from `.ips` reports or `--build`), or
reads `--dsc` (a `.tsv` table, a symbol directory, or a raw `dyld_shared_cache` binary), `--kernel`, and `--symbols`.
Without tables, an address prints as `dsc 0x<unslid>`, `k 0x<unslid>`, or `<image>+0x<offset>`.

A kernel table fits one kernel, so `symbols --kernel` writes `symbols/kernels/<UUID>.tsv`, named by the kernel's
LC_UUID. A capture's header and the kernel's own log records carry the same UUID. Each boot's sections, each capture
and each crash report use the table of the kernel that made them. Without one they print raw addresses, with a line
naming the kernel that has no table. A `kernel.tsv` under a build directory is ignored. Make the table from the build
output you deploy, with the same flags. A remote build leaves the kernel on the cluster, so fetch it first:

```sh
bazel build --config=ios27 --//kernel:recorder --//kernel:kprof --remote_download_outputs=toplevel //:kernel
bazel run //tools/perf -- symbols --kernel \
  "$PWD/$(bazel cquery --config=ios27 --//kernel:recorder --//kernel:kprof --output=files //:kernel)"
```

## Flight recorder

A debug kernel built with `--//kernel:recorder` keeps the last two to three seconds of the scheduler, system calls,
faults, disk reads, the SD queue's picks, the GPU's jobs and waits and the frame timeline in a ring, with every busy
core's kernel and user stack sampled every 4 ms. It also runs kprof for the first four minutes of the boot. It costs
the render thread an estimated 0.04 to 0.2 ms a frame, so measure frame times on a build without it.

Five things ask for a capture: Capture on the left Joy-Con or a Bluetooth controller, a busy stretch of 250 ms on the
main thread of SpringBoard, backboardd or a focal app, a present six periods or more late, a second in which most
presents came two periods or more apart while at least 12 came, and slow work an app reports. The fourth catches a
steady 30 Hz scene once per slow stretch, and a second paced well arms it again.
Every press is captured, ahead of anything else waiting. Automatic captures are at least 2 s apart, and 10 s for the
same reason and thread; each refusal is logged with its cause. A capture copies the ring and a stackshot into memory
within tens of milliseconds; the stackshot stops every CPU for about 3 ms. A low-priority thread compresses and writes
the capture later, when nothing else wants a core. Captures wait in memory uncompressed. Once they fill it, as at boot,
a new automatic capture is dropped before it stops any CPU, and a press takes the ring of an automatic one.

A capture is one `Switch-recorder-<n>.rec` in the crash folder, which `pull` copies. Its text header names the boot, the
trigger and how soon each step ended. The store keeps as many files as a tenth of the free space holds. When it is full,
a new capture replaces another boot's file first, then one of this boot's automatic captures after its first eight. An
automatic capture never replaces a press. A file with no header was pulled while it was being written. Older kernels
wrote `Switch-recorder-<n>.ktrace` and `.kcdata`, which the report still reads.

The report names the thread that triggered a capture, what ran in the second before, its stacks, who woke it and what
it waited on. For a hang it gives the stretch's split (on a core, blocked, waiting for a core), the thread's faults
and the disk reads they waited behind, with each read's I/O tier. It also covers page-in I/O, the SD queue, shared-cache
unnests, the GPU's submissions, and the compositor's waits on other processes' work. For the render server it splits
each frame into time recording and time waiting for the Metal driver, and says when the frame's first GPU submission
left. A frame that waits after that submission was encoded after its commit. Submissions in more than one group mean
more than one commit in the frame, or a late frame that ran into the next. `report --crashes <folder>` with
no archive summarises the captures alone. `sysctl debug.switch_recorder` gives the ring's span and event rate, the
captures in memory and written, and the refusals by cause.

A dossier covers scheduling too. For the render server's frame threads and the busiest foreground thread it gives the
priority, the time on a core, and how long each wake waited for a core: onto an idle core, onto a busy one, or after a
preemption, with the thread that preempted it. It also gives how often the thread came back on a different core. For
idle cores it reports how long each took to answer a wake. A core in WFI takes the interrupt in under ten microseconds.
Wakes that took 25 or more are counted apart, with how many found the core already inside an interrupt handler; the
rest read as a core back from power-down, which is an inference. A recorder kernel settles it: it writes one event when
a power-down ends, saying whether an interrupt, its wake timer or the firmware returning at once ended it.

A dossier also lists the frames swapped around the trigger. Each frame has the compositor's GPU jobs (kick, and start
and end on the GPU), then its vsync, present, the present's completion, flip, latch and the time it went on screen, and
its render passes when the archive holds Apple's FrameUpdate signpost for that swap. GPU times come from the GPU's own
stamps, placed on the CPU clock by the interrupt pass that saw each job end. The dossier also gives the CPU, GPU and
memory clocks and the wait windows SFI held for (boot, launch, touch): their state at the window's start and every
change inside it. It counts how often SFI parked a thread in the window, by class and by process, names the threads
parked most with their ids, and says whether SpringBoard or backboardd was ever parked. A recorder kernel writes the
timeline's tracepoints and stamps each job's start and end for this; the render thread pays one tracepoint per GPU
submission and one per swap.

On iOS 27 a dossier also says whether release-buffer notifications reach Core Animation, and when its vsync callback
ran against its vsync time T. A display that publishes `SupportRelbufInfoCb` makes Core Animation's timer fire 500 us
before T. The render thread then goes ahead at once if it has already heard a notification whose time is less than
750 us before T, and otherwise waits until T or the next notification. The dossier counts the notifications the
display sent and those the family failed to send, the ones Core Animation's callback heard, and its vsync callbacks,
and gives how long each send took. It gives how long the render thread waited before each frame and whether the newest
notification it had heard was fresh. When delivery works, sent, heard and vsync callbacks come out about equal, none
fail, the render thread hardly waits, and the callback runs before T. A display that does not publish the key, as a
J181 does not, reads "not offered": nothing is sent and the callback runs just after T.

A kernel with the swap-stage tracepoints also splits each of the render thread's swap submits: the whole submit, our
validateSwap, our kick (and inside it a direct present's offer, of which the completion flip it arms), the family's
share (the rest of the submit) and the Mach trap around it, whose remainder is IPC and the user client.

The report's Release-buffer info section reads the archive: the display's first send (debug kernels) and every
"dropped release buffer info" line the family logged, with the most in one second. A drop every frame means the family
is logging on the hot path.

## A session

1. Boot a debug build (with `--//kernel:recorder` to get dumps, or `--//kernel:kprof` for background CPU attribution).
   Let it settle for ten minutes so the post-boot work is over.
2. Unplug and do the scenario. Note when you started and give that time to `report --start`. Launch each app twice,
   since the first launch after a boot is cold. Press Capture on the left Joy-Con right after a hitch to capture the
   seconds before it. The report lists each press with the hangs that followed it.
3. Plug in and run `pull`. It pulls back to the end of the last pull in the same folder, and the report names any
   stretch with no record at all. Pass `--no-crashes` and `--exact-age` for a short log-only pull.

## Hitches, traces and live captures

`hitches` dissects each slow or missed-deadline frame in a `.rec` dump (or a folder of dumps). It links UIKit's update
cycle (`0x2b8701e8`), Core Animation's commit (`0x31ca0004`), render-server receive (`0x31ca0008`), compositor render
(`0x31ca000c`), GPU PTIMER jobs, flip, latch, and `frameinfo` (`0x31ca002c`) into one frame window. For each hitch it
reports the frame's cause (`compositor+gpu`, `compositor-cpu`, `compositor-blocked`, `gpu-bound`, `app-cpu`,
`app-blocked`, `app-pagein-io`, `app-preempted`, `app-sfi-parked`, `dvfs-ramp`), off-CPU blocks with active syscall,
VM fault, disk read, turnstile inheritor and waker, frame-scoped symbolized stacks with CPI, clocks, SD wire time, and
the busiest threads on other cores. Idle low-cadence gaps where the app slept in its runloop are filtered unless
`--include-low-cadence` is passed.

`trace` exports a `.rec` or `.ktrace` dump as Chrome Trace Event JSON (gzipped when `--out` ends in `.gz`) for
`https://ui.perfetto.dev`. Tracks cover CPU 0..3 scheduling, display frames and inter-latch intervals, per-channel GPU
jobs, SD ops and flushes, CPU/GPU/EMC clocks, UIKit and Core Animation spans, VM faults, disk I/O, slow syscalls,
symbolized kperf samples with CPI, and wakeup flow arrows.

`live` checks device status and background CPU noise via `switch-ctl` and `top`, drives a gesture scenario
(`switcher-scroll`, `home-swipe`, `spotlight`, `control-center`, `app-launch`, `idle`, `manual`), and captures the
result. On a recorder boot it sets `debug.switch_recorder_period_us` if `--period-us` is passed (default 4000 us, range
250..100000 us), triggers `debug.switch_recorder_mark=1`, pulls only the single new `.rec` file over SSH, runs
`hitches`, and writes `trace.json.gz`. On a non-recorder debug boot it takes a `stackshot -i` burst during the gesture,
optionally posts the `ca-passes` and `frame-weights` notifications, and pulls a short log archive for Apple's stall
signposts.
