# Future hardware captures

Follow-up measurements to run on Switch OLED (`24B119` and `21H461`) after the six fixes on `perf-plan` land. Each run
should log the deployed git commit, kernel UUID, `24B119` translated shared-cache CodeDirectory hash, and GPU pack stack
hash. Keep uninstrumented timing traversals separate from `--//kernel:recorder` and `frame-weights` captures, and let
the device settle for 10 minutes after boot unless the capture specifically tests cold startup.

## 1. PMUv3 A/B for `a64plan2` locality and the 64 KiB shared-cache TLB allocator

Test the two CPU/VM changes one at a time on the same `24B119` thermal and clock state:

1. Baseline build (old `24B119` cache pin, old kernel).
2. Rebuilt `24B119` cache pin with locality-first `a64plan2` and the inline pass (`c8aa75805`), keeping the kernel
   unchanged.
3. Re-enabled 64 KiB shared-cache allocator in XNU, keeping the baseline cache pin.
4. Both changes together.

On each build, run `ui.cc_widgets_pacing`, `anim.timing` (90 degree loaded and idle), `pacing.text`, Today View scrolls
in both directions, and Control Center open/paging/dismiss. Record EL0 PMUv3 counters per thread (cycles, instructions,
branch misses `0x10`, L1I refills `0x01`, L1I/L1D TLB refills `0x02`/`0x05`, speculative store-exclusive pass/fail
`0x6d`/`0x6e`), shared-cache 64 KiB contiguous PTE counts and promotion/demotion counts, and `a64x` trap counts. Check
sampled `SpringBoard` and `backboardd` user PCs against the translated cache to see whether FP16 or JSCVT stubs execute
during real UI work.

## 2. BL31 C7 idle resume register state

Capture per-core `MIDR`, `CPUACTLR`, `CPUECTLR`, `ACTLR`, `L2CTLR`, and `L2ACTLR` immediately before PSCI `CPU_SUSPEND`
(`0x40000007`) and immediately after resume, along with C7 entry count and residency. `BL31` disables instruction, data,
and table-walk L2 prefetch in `CPUECTLR` during core-off. Confirm whether resume restores the board prefetch bits or
leaves them cleared.

## 3. Control Center 90-pass frame weights and compositor CPU split

Take an uninstrumented Control Center capture (open, page swipe, dismiss) with actual scroll offsets, client commits,
calibrated `GPUStartTime`/`GPUEndTime`, and swap latch intervals.

On a second traversal, trigger frame weights after SpringBoard publishes the heavy panel so the four captured command
buffers land inside the 90-pass burst instead of single-pass frames after it:

```sh
idevicenotificationproxy -u <udid> post com.brunostjohn.switch.debug.frame-weights.backboardd
bazel run //tools/devicerun:frame_weights -- "$PWD/a.logarchive" --pack <pack.bin>
```

Confirm a 90+ pass CA frame and collect target dimensions, draw states, fixed-function ROP vs twin vs interlock draw
counts, covered pixels, compression hits and fallbacks, untouched memoryless attachment elisions, fused pass counts, and
barrier counts. Pair a separate `--//kernel:recorder` run (4 ms stack sampling) over the same paging gesture to divide
the remaining `SpringBoard` client work (~28 ms median between gesture action and commit) and `backboardd`
`display.primary` / `gm20b.submit` CPU across CA traversal, heap placement, and Metal encoding.

## 4. Cold widget-grid tier-0 pipeline pack check

On a cold boot running `ui.cc_widgets_pacing`, verify why `PBGRAXmw_TmuaA3S1Xhfu_Isrc_Isup` and
`PBGRAXmw_TmuaBaddA3S1Xhfu_Isrc_Isup` previously spent 195 ms and 165 ms inside a 380 ms startup frame when both keys
(`4acf49f454609d11` and `66c866e802be575a`) already exist in local `24B119` tier-0 pack records 2077 and 2844. Log the
runtime key lookup, chosen pipeline form, pack hit/miss status, and time spent in lookup versus pipeline object
materialization.

## 5. Today View prefetch contract and pre-commit client gaps

Verify the updated `24B119` Today View `visibleGridCellIndexes` / `prefetchedGridCellIndexes` patch across scroll down,
scroll back up, overscroll, hide and reopen, locked/protected snapshots, and a widget whose live content updates. Count
visibility transitions per configuration, snapshot reads, and page-ins, and check whether the Maps/Tips/Batteries
first-scroll stall drops enough after the TLB and `a64plan2` fixes or still needs widget preparation changes.

During `ui.cc_widgets_pacing` warm reveals, real Control Center opening, and `ui.renderbox`, collect 4 ms main-thread
stacks (`--//kernel:recorder`) covering the ~206 to 212 ms before `CA::Transaction::commit` in `CCRevealStage`, the ~1.2
s gap between Control Center presentation-begin and commit start, and the 209 to 244 ms `ui.renderbox` client commits.

## 6. Storage fairness, async CMD49 flush windows, and multi-second hangs

Verify demand-read queue latency and APFS transaction flush latency under sustained write load after the
`SwitchSdPick.h` fix on both `21H461` and `24B119`. Check whether ready Tier-0 reads sit idle past the 50 ms cutoff in
`SwitchSdWait.h` while an async CMD49 flush is pending between CMD48 status polls.

If an APFS transaction still exceeds 1 s or a multi-second `SpringBoard` / `Preferences` freeze recurs, capture on one
clock: the waiter's VM object and offset, pager I/O, oldest eligible demand-read age, SD pick reason, CMD49/CMD48/DAT0
completion, and the `FrontBoard` SQLite queue owner (`FBSqliteApplicationDataStoreRepository`).

## 7. iOS 17 (`21H461`) baseline and boot widget watchdogs

Run the shared controls (`pacing.text`, `anim.timing`, opaque tiles, Today View, Control Center) on `21H461` (`ios17`,
native `arm64` without `a64x`) to measure how much of the remaining userspace CPU is intrinsic to Cortex-A57 versus
`24B119` translation and iOS 27 framework cost.

Check the six `boot widgets.timeline-watchdog` failures (`WorldClockWidget`, `PhotosReliveWidget`,
`mobilenotes.WidgetExtension`, and siblings) in `devicerun` with `.appex` widget extensions banded (`BAND_WIDGET` in
`switch_boot_band.c`) versus unbanded to see whether they are boot-band starvation or a separate WidgetKit/Chrono
contract gap.
