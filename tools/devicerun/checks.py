"""Every device check, by subsystem: the agents' device test lists as data.

`source` names where the line's format string lives (an Apple line: the archive it was seen in). 'report' and
'timeline' checks are INFO: open issues whose count is the baseline for their fix, and manual steps to read in order.
"""

from tools.devicerun.apps import APPS
from tools.devicerun.audio import AUDIO
from tools.devicerun.battery import BATTERY
from tools.devicerun.commit import COMMIT
from tools.devicerun.cpu import CPU
from tools.devicerun.cut import CUT
from tools.devicerun.dispatch import DISPATCH
from tools.devicerun.hwtest import (
    DECODE_READBACK_RUNS,
    DECODE_VIEWS_RUNS,
    HWTEST,
    KILL_WINDOWS,
    READBACK_RUNS,
    RUN_WINDOWS,
    TIR_ROWS_RUNS,
    TRANSFER_FAILED_RUNS,
)
from tools.devicerun.joycon import JOYCON
from tools.devicerun.launch import LAUNCHES
from tools.devicerun.lockscreen import LOCKSCREEN
from tools.devicerun.memory import MEMORY
from tools.devicerun.morning import MORNING
from tools.devicerun.motion import MOTION
from tools.devicerun.owed_all import GROUPS as OWED
from tools.devicerun.pack_image import PACK_IMAGE
from tools.devicerun.pretranslated import PRETRANSLATED
from tools.devicerun.protection import PROTECTION
from tools.devicerun.rules import REPORT, TIMELINE, Check
from tools.devicerun.shared_cache import SHARED_CACHE
from tools.devicerun.springboard import OBSERVATIONS, SPRINGBOARD
from tools.devicerun.stutter import STUTTER
from tools.devicerun.textures import TEXTURES
from tools.devicerun.usb import USB

LAUNCHD = 'launchd'
KERNEL = 'kernel'
SPAWNED = 'Successfully spawned'
REFUSAL_SUBSYSTEM = 'com.brunostjohn.switch.refusal'
# The driver's line for the first command buffer each predicate fails in a process (the error's MTLCommandBufferError
# code); `none` is a failure no predicate gave
FAILED_LINE = (
    r'^(?P<who>{who})\[\d+\] (?P<predicate>[\w.]+): a command buffer failed '
    r'\(MTLCommandBufferErrorDomain (?P<code>\d+)\)'
)
FAILED_SOURCE = 'drivers/TegraGM20BMetal (c38-audit/failed-counts/CONTRACT.md)'
# What a kill gives a command buffer of the killed channel (TegraGM20BMetalFinish.mm killError: 3 a fault, with the
# description an M4 Max's GPU address fault carries; 2 a hang, else 1, no description, so Foundation's text)
KILLED_FAILURE = (
    r'^[^\[]+\[\d+\] none: a command buffer failed \(MTLCommandBufferErrorDomain '
    r'(?:3\): Caused GPU Address Fault Error \(0000000b:kIOGPUCommandBufferCallbackErrorPageFault\)'
    r'|(?P<code>[12])\): The operation couldn.t be completed\. \(MTLCommandBufferErrorDomain error (?P=code)\.\))'
)
GPU_METAL_SUBSYSTEM = 'com.brunostjohn.switch.TegraGM20BMetal'
# ui.title_scroll's repetitions past the first, each a window from its SwitchMark line's time less its ms: backboardd's
# work in them is judged against "every repetition after the first draws from what the first made"
TITLE_SCROLL_REPS = 'hwtest.title-scroll-reps'
# The kernel's one line for a writer promise given up: its maker (the channel owner holding its fence word) and reader
PROMISE_GIVEN_UP = (
    r"tegra-gm20b: (?P<owner>.+?)'s writer promise at fence offset \d+ \(value \d+\) was not kept: "
    r'(?P<waiter>.+?) waited (?P<waited_ms>\d+) ms for it'
)
PROMISE_UNKEPT_WINDOWS = 'gpu.promise-unkept-windows'

GROUPS: dict[str, list[Check]] = {
    'launchd': [
        Check('launchd.lskdd', 'r32-cpuhog', 'Successfully spawned lskdd[', process=LAUNCHD, note='was 158 in 158 s'),
        Check(
            'launchd.prngseedd',
            'perf1-daemons',
            ('Successfully spawned seputil[', 'exited due to exit('),
            process=LAUNCHD,
            subsystem='com.apple.prngseedd',
            note='was 203 respawns in 34 min on boot 2',
        ),
        Check('launchd.sepupdatetimer', 'r32-cpuhog', SPAWNED, process=LAUNCHD, subsystem='com.apple.SepUpdateTimer'),
        Check(
            'launchd.sepupdatetimer-throttle',
            'r32-cpuhog',
            'throttled by',
            process=LAUNCHD,
            subsystem='com.apple.SepUpdateTimer',
            note='was ~6/min idle',
        ),
        Check('launchd.maild', 'r32-cpuhog', SPAWNED, 'rate <= 1', process=LAUNCHD, subsystem='com.apple.email.maild'),
        Check('launchd.financed', 'r32-cpuhog', SPAWNED, 'rate <= 1', process=LAUNCHD, subsystem='com.apple.financed'),
        Check(
            'launchd.identityservicesd',
            'r32-cpuhog',
            SPAWNED,
            'rate <= 1',
            process=LAUNCHD,
            subsystem='com.apple.identityservicesd',
        ),
        Check(
            'launchd.spawns',
            'r32-cpuhog',
            SPAWNED,
            REPORT,
            process=LAUNCHD,
            show=('job',),
            note='per label; pass --start/--end around 10 idle minutes',
        ),
        Check('launchd.throttled', 'r32-cpuhog', 'throttled by', REPORT, process=LAUNCHD, show=('job',)),
        Check(
            'launchd.cameracaptured-jetsam',
            'r119-rawgaps',
            'JETSAM_REASON_MEMORY_PERPROCESSLIMIT',
            process=LAUNCHD,
            subsystem='com.apple.cameracaptured',
            note='boot 15: killed and started again every ~20 s',
        ),
    ],
    'camera': [
        Check(
            'camera.gpu-work',
            'r119-rawgaps',
            'TegraGM20BMetal: cameracaptured',
            process='cameracaptured',
            subsystem=GPU_METAL_SUBSYSTEM,
            note='no camera, so no effect shaders to compile (boot 15: 160 pipelines a launch)',
        ),
    ],
    'mobilegestalt': [
        Check(
            'mg.cache-dropped',
            'r32-cpuhog',
            'MobileGestalt cache dropped',
            'boots <= 1',
            process=KERNEL,
            regex=r'SwitchRawBoot: (?P<reason>.+?): MobileGestalt cache dropped \((?P<error>-?\d+)\)',
            show=('boot', 'reason'),
            source='kernel/xnu-10063.141.1/bsd/kern/kern_exec.c',
            note='the first boot after a deploy only; was every boot',
        ),
        Check(
            'mg.cache-drop-error',
            'r32-gpucaps',
            'MobileGestalt cache dropped',
            'max(error) == 0',
            process=KERNEL,
            regex=r'cache dropped \((?P<error>-?\d+)\)',
            source='kernel/xnu-10063.141.1/bsd/kern/kern_exec.c',
        ),
        Check('mg.helper-rewrite', 'r32-cpuhog', 'MGCache was not valid', 'boots <= 1', process='MobileGestaltHelper'),
        Check(
            'mg.artwork-featureset',
            'r32-gpucaps',
            "couldn't get 'kMGArtworkGraphicsFeatureSetClass'",
            show=('process',),
            note='was ~20 processes per launch',
        ),
        Check('mg.corevideo-hardware-platform', 'r32-hwaudit', 'Failed to read HardwarePlatform', show=('process',)),
        Check('mg.ams-hardware-platform', 'r32-hwaudit', 'Failed to obtain hardware platform', note='was x24'),
        Check(
            'mg.soc-generation',
            'r32-hwaudit',
            'Failed to copyDeviceTreeProperty',
            regex='soc-generation',
            show=('process',),
            note='was x134/10 min',
        ),
        Check('mg.corner-radius', 'r32-hwaudit', 'Failed to copyDeviceTreeProperty', regex='display-corner-radius'),
        Check('mg.ssdevice-dt', 'r32-hwaudit', "Couldn't get dt for user agent", REPORT, note='was x57'),
        Check(
            'mg.kernel',
            'big-boot',
            'Darwin Kernel Version ',
            REPORT,
            process=KERNEL,
            regex=r'Version (?P<darwin>\d+)\.',
            show=('darwin',),
            source='xnu (25: iOS 27, 23: iOS 17); the usb group reads its own boot, so this group keeps its own',
        ),
        Check(
            'mg.screen-class',
            'big-boot',
            'PUIProgressWindow got screen class',
            'count >= 1',
            regex=r'got screen class (?P<screen_class>-?\d+)',
            where='screen_class == 21',
            applies='mg.kernel darwin=25',
            show=('process', 'screen_class'),
            source='ProgressUI (24B119), boot 2693043C; switch_ui_scale_sites_24B119.h',
            note="MobileGestalt's main-screen-class at the boot logo, J181's on 27; was -1",
        ),
        Check(
            'mg.screen-class-17',
            'big-boot',
            'PUIProgressWindow got screen class',
            'count >= 1',
            regex=r'got screen class (?P<screen_class>-?\d+)',
            where='screen_class == 11',
            applies='mg.kernel darwin=23',
            show=('process', 'screen_class'),
            source='ProgressUI (21H461); switch_ui_scale_sites_21H461.h',
            note="MobileGestalt's main-screen-class at the boot logo, J120's on 17; was -1",
        ),
        Check(
            'mg.screen-class-unsupported',
            'big-boot',
            'Unsupported screen class',
            show=('process',),
            source='ProgressUI (24B119), boot 2693043C',
            note='was once per boot (backboardd) and once per data migration (datamigrator, with a stackshot)',
        ),
    ],
    'metal': [
        Check('metal.ioacceldevice', 'r32-gpucaps', 'Failed to create an IOAccelDevice', process='backboardd'),
        Check('metal.fig-histogram', 'r32-gpucaps', 'FigMetalHistogram', process='mediaserverd', level='error'),
        Check('metal.fig-colorcube', 'r32-gpucaps', 'FigColorCube', process='mediaserverd', level='error'),
        Check('metal.affine-gpu', 'r32-gpucaps', 'affineGPUMetalV2', process='mediaserverd', level='error'),
        Check('metal.gles-context', 'r32-gpucaps', 'glContext != ', process='mediaserverd'),
        Check('metal.boimport-refused', 'r32-gpufixed', 'BoImport', REPORT, process=KERNEL, regex='refused'),
        Check(
            'metal.gpu-role',
            'r32-gpucaps',
            'setGPURole:pid: failed',
            REPORT,
            process='runningboardd',
            note='open; was x206/10 min',
        ),
        Check(
            'metal.qc-binary-archive', 'r30-frames', 'Metal failed to load binary archive', REPORT, process='backboardd'
        ),
    ],
    'gpu': [
        Check(
            'gpu.imports',
            'r32-gpufixed',
            'tegra-gm20b: imports ',
            'p99(p99) <= 4000',
            process=KERNEL,
            regex=r'imports (?P<n>\d+) in (?P<ms>\d+) ms .*?total p50 (?P<p50>\d+) p99 (?P<p99>\d+) '
            r'max (?P<max>\d+) us.*?(?P<slow>\d+) over 4 ms',
            source='drivers/TegraGM20B/gpu_stats.c stats_imports (r32-gpufixed-importstats)',
            note='debug kernels; us per window',
        ),
        Check(
            'gpu.imports-max',
            'r32-gpufixed',
            'tegra-gm20b: imports ',
            REPORT,
            process=KERNEL,
            regex=r'max (?P<max>\d+) us',
            show=('max',),
        ),
        Check(
            'gpu.slow-import',
            'r32-gpufixed',
            'tegra-gm20b: slow import ',
            REPORT,
            process=KERNEL,
            regex=r'slow import (?P<owner>\S+) (?P<kib>\d+) KiB.*?: (?P<us>\d+) us =',
            show=('owner', 'kib'),
            source='drivers/TegraGM20B/gpu_stats.c (r32-gpufixed-importstats)',
            note='imports over 4 ms',
        ),
        Check(
            'gpu.surface-locks',
            'r30-lows',
            'tegra-gm20b: IOSurface ',
            REPORT,
            regex=r'IOSurface (?P<surface>\d+) \((?P<kib>\d+) KiB\) CPU (?P<mode>[a-z -]+?) by (?P<locker>[^\[]+)\[',
            show=('locker', 'mode'),
            source='drivers/TegraGM20B/TegraGM20BCoherency.cpp trace',
        ),
        Check(
            'gpu.framebuffer-locker',
            'r30-lows',
            'tegra-gm20b: IOSurface ',
            REPORT,
            regex=r'IOSurface (?P<surface>\d+) \(3840 KiB\) CPU (?P<mode>[a-z -]+?) by (?P<locker>[^\[]+)\[',
            show=('locker', 'mode'),
            source='drivers/TegraGM20B/TegraGM20BCoherency.cpp trace',
            note='who CPU-locks the framebuffers, how often, read or write',
        ),
        Check(
            'gpu.coherency',
            'r30-lows',
            'tegra-gm20b: coherency ',
            REPORT,
            process=KERNEL,
            regex=r'coherency (?P<invalidations>\d+) lock invalidations \((?P<kib>\d+) KiB\)',
            show=('invalidations', 'kib'),
            source='drivers/TegraGM20B/gpu_stats_tick.c',
        ),
        Check(
            'gpu.rainbow',
            'r30-lows',
            'SwitchMetal: IOSurface ',
            REPORT,
            subsystem=GPU_METAL_SUBSYSTEM,
            regex=r'IOSurface (?P<surface>\d+) .* image (?P<what>.+?) at seed (?P<seed>\d+)',
            against='gpu.surface-locks',
            key='surface',
            source='drivers/TegraGM20BMetal/TegraGM20BMetalTexture.mm traceSurfaceImage',
            note='a seed that moves with no kernel lock/unlock line is a writer the locks never see',
        ),
        Check(
            'gpu.vibrancy-elided',
            'r31-rawblend',
            ' fb=',
            'sum(elided) > 0',
            subsystem=GPU_METAL_SUBSYSTEM,
            regex=r'fb=(?P<barriers>\d+)/(?P<elided>\d+)/(?P<anycolor>\d+)/(?P<interlocked>\d+)\((?P<mode>[^)]*)\)',
            source='drivers/TegraGM20BMetal/TegraGM20BMetalRates.mm raw 5 s line',
            note='debug (SWITCH_FRAME_TIMELINE)',
        ),
        Check(
            'gpu.present-unavailable',
            'r30-frames',
            'tegra-gm20b: GPU present unavailable',
            process=KERNEL,
            source='drivers/TegraGM20B/gpu_present.c',
        ),
        Check(
            'gpu.mmu-fault',
            'r27-vm16k',
            ' on channel ',
            process=KERNEL,
            regex='fault',
            source='drivers/TegraGM20B/gpu_hang.c (nvkm fault reports)',
        ),
        Check(
            'gpu.acquire-timeout',
            'x1-kern2',
            'tegra-gm20b: semaphore acquire timed out on ',
            REPORT,
            process=KERNEL,
            regex=r'timed out on (?P<who>.+) \(channel \d+\) (?P<ms>\d+) ms after its kick .* waits on (?P<what>.+)',
            show=('who', 'ms', 'what'),
            source='drivers/TegraGM20B/gpu_acquire.c',
            note='first boots: ms near 1000: PTIMER scale right; METHOD0 address 0x74 (SYNCPOINTB): syncpoints too',
        ),
        Check(
            'gpu.acquire-unfired',
            'x1-kern2',
            'acquire timeout armed and no ACQUIRE interrupt',
            process=KERNEL,
            source='drivers/TegraGM20B/gpu_acquire.c',
            note='the acquire deadline did not survive the PBDMA switching the channel out',
        ),
        Check(
            'gpu.acquire-storm',
            'x1-kern2',
            'raised ACQUIRE again',
            process=KERNEL,
            source='drivers/TegraGM20B/gpu_acquire.c',
            note='the interrupt came back with the timeout off: masked, hangs left to the waits',
        ),
        Check(
            'gpu.ctxsw-timeout',
            'x1-kern2',
            'tegra-gm20b: context switch timed out',
            REPORT,
            process=KERNEL,
            source='drivers/TegraGM20B/gpu_hang.c tgm_ctxsw_decide (engine line: gpu_describe.c)',
        ),
        Check(
            'gpu.iosurface-merge',
            'x1-kern2',
            'while a CPU write lock holds it',
            REPORT,
            process=KERNEL,
            source='drivers/TegraGM20B/TegraGM20BViews.cpp tgm_views_gpu_writes',
            note='a GPU write into a block-linear surface under a CPU write lock (macOS logs the same misuse)',
        ),
        Check(
            'gpu.pbentry',
            'r121-crashgpu',
            '[PBENTRY] ch ',
            process=KERNEL,
            regex=r'\.gpu: fifo: PBDMA\d: \w+ \[PBENTRY\] ch \d+ \[\w+ (?P<who>[^\]]+)\]',
            show=('who',),
            source='drivers/TegraGM20B/gpu_hang.c (nvkm PBDMA interrupt)',
            note='the GPU fetched a zero push word; boot 15: MercuryPosterExt x76, its raw push ring a system BO',
        ),
        Check(
            'gpu.channel-killed',
            'ds3',
            'channel killed, GPU running: ',
            REPORT,
            process=KERNEL,
            regex=r'tegra-gm20b: GPU error in (?P<owner>.+?) \(channel \d+\): channel killed, GPU running: ',
            show=('owner',),
            source='drivers/TegraGM20B/gpu_hang.c tgm_chan_killed',
            note='client channels the kernel killed: a fault, the hang rule, or destroyed with its work still running',
        ),
        Check(
            'gpu.tir-rows-errors',
            'boot2-correctness',
            'channel killed, GPU running: gr: DATA_ERROR ',
            process=KERNEL,
            regex=(
                r'tegra-gm20b: GPU error in SwitchHWTest\w* \(channel \d+\): channel killed, GPU running: gr: '
                r'DATA_ERROR (?P<code>[0-9a-f]{8}) .*? mthd (?P<method>[0-9a-f]+) data (?P<data>[0-9a-f]+)'
            ),
            show=('code', 'method', 'data'),
            per=TIR_ROWS_RUNS,
            per_count='killed',
            source='drivers/TegraGM20B/gpu_hang.c tgm_chan_killed',
            note="the class error of each mixed-pass probe row the class killed, in the rows' order (a run's "
            'row_<name>=killed fields; tools/benchloop/gr_class_errors.txt names the code): one kill a killed row',
        ),
        Check(
            'gpu.promise-given-up',
            'ds3',
            'was not kept: ',
            REPORT,
            process=KERNEL,
            regex=PROMISE_GIVEN_UP,
            show=('owner', 'waiter'),
            source='drivers/TegraGM20B/gpu_promise_giveup.c giveup_report',
            note="writer promises given up: each an unkept promise at its 5 s bound, its holder's armed one or, when "
            'nothing armed it (a holder stopped before its wait, gpu.path.promise_unkept), 5 s from its first '
            "reader's wait; a kept promise is never given up (its job's end, or the hang rule's kill, releases it)",
        ),
        Check(
            'gpu.promise-given-up-after-kill',
            'ds3',
            'was not kept: ',
            process=KERNEL,
            regex=PROMISE_GIVEN_UP,
            preceded='gpu.channel-killed',
            within=2.0,
            key='owner',
            source='drivers/TegraGM20B/gpu_promise_giveup.c giveup_report',
            note="a promise given up whose maker's channel a kill named in the 2 s before it: that kill's retirement "
            'releases it (abandon and raise), never the give-up',
        ),
        Check(
            PROMISE_UNKEPT_WINDOWS,
            'kernel-sched',
            ('HWTEST gpu.path.promise_unkept ', 'HWTEST gpu.path.present_promise ', 'was not kept: '),
            REPORT,
            regex=(
                r'(?:^HWTEST (?P<id>gpu\.path\.(?:promise_unkept|present_promise)) (?:PASS|FAIL|SKIP)(?: .*)? ms='
                r"|tegra-gm20b: (?P<owner>SwitchHWTest\w*)'s writer promise at fence offset \d+ \(value \d+\) was not kept: "
                r'(?P<waiter>.+?) waited )(?P<ms>[\d.]+)(?: ms for it| why=|$)'
            ),
            show=('id', 'owner', 'waiter'),
            source='apps/hwtest/tests/PromiseUnkeptPathTest.swift, apps/hwtest/tests/PresentPromisePathTest.swift, '
            'drivers/TegraGM20B/gpu_promise_giveup.c',
            note='windows containing gpu.path.promise_unkept, gpu.path.present_promise, or SwitchHWTest '
            'gpu.promise-given-up lines that excuse promise-only waits in gpu.compositor-foreign-waits',
        ),
        Check(
            'gpu.compositor-foreign-waits',
            'kernel-sched',
            ' compositor jobs waited on foreign work (',
            process=KERNEL,
            regex=(
                r'tegra-gm20b: (?P<jobs>\d+) compositor jobs waited on foreign work '
                r'\((?P<fences>\d+) fences, (?P<promises>\d+) promises, (?P<events>\d+) events; '
                r'(?P<host1x>\d+) host1x waits\), queue mean (?P<mean>\d+) us max (?P<max>\d+) us \((?P<timed>\d+)\)'
            ),
            where='jobs > 0',
            show=('jobs', 'fences', 'promises', 'events', 'max'),
            during=PROMISE_UNKEPT_WINDOWS,
            within=5.5,
            excusable=r'\(0 fences, [1-9]\d* promises, 0 events;',
            source='drivers/TegraGM20B/gpu_stats_tick.c',
            note='debug kernels: compositor foreign GM20B fences and shared events always fail; foreign writer '
            'promises are excused only inside a gpu.path.promise_unkept, gpu.path.present_promise, or SwitchHWTest '
            'gpu.promise-given-up window',
        ),
        Check(
            'gm20b.zbc-full-lines',
            'zcull-comp',
            'table is full (every process',
            'repeats == 0',
            subsystem=GPU_METAL_SUBSYSTEM,
            level='error',
            regex=(
                r"^SwitchMetal: (?P<process>\S+)\[(?P<pid>\d+)\] the GPU's ZBC (?P<type>colour|depth) table is full "
                r"\(every process's, never emptied\)"
            ),
            show=('process', 'pid', 'type'),
            source='drivers/TegraGM20BMetal/comp.cpp',
            note='one line a process and type (zbc.h firstFull); gpu.gm20b.zbc_full fills the colour table for the '
            'rest of the boot, so each process that then asks a colour logs one; a second of one type from one '
            'process (its pid: a relaunched process is another) is a repeat',
        ),
        Check(
            'gpu.vic-read-refused',
            'lost-work-3',
            ('tegra-gm20b: MC refused a VIC read at ', ' err 6000006c at '),
            process=KERNEL,
            regex=r'MC refused a VIC read at (?P<addr>[0-9a-f]+): |MC [0-9a-f]+ err 6000006c at (?P<latched>[0-9a-f]+)',
            show=('addr', 'latched'),
            source='drivers/TegraGM20B/gpu_stats_tick.c (debug kernels), gpu_describe.c',
            note='the memory controller refused a VIC read: past its last page, the tail (TegraVIC.cpp kTailPages) '
            'falls short of the over-fetch; into its pages, a source bound by the checker',
        ),
    ],
    'display': [
        Check(
            'display.colour',
            'r32-color',
            'SwitchDisplay: colour ',
            TIMELINE,
            process=KERNEL,
            source='drivers/NativeMobileDisplay/TegraDisplayColor.cpp',
            note='manual: Night Shift, Grayscale, Classic Invert, Color Filters, Reduce White Point',
        ),
        Check('display.ax-matrix', 'r32-color', 'IOMFB was not able to set accessibility matrix', process='backboardd'),
        Check(
            'display.frame-end-idle',
            'r32-color',
            'SwitchDisplay locks: ',
            'max(unexplained/ms*1000) < 5',
            process=KERNEL,
            regex=r'; (?P<ms>\d+) ms, (?P<swaps>\d+) swaps, (?P<irqs>\d+) DC A interrupts, (?P<unexplained>\d+) not '
            r'explained by debug holders',
            where='swaps == 0',
            source='drivers/NativeMobileDisplay/NativeLegacyDisplay.cpp (noteFrameEndRouted, SwitchFrameEndHolder.h)',
            note='DC A interrupts/s in windows with no swaps, less the frame ends the debug-only holders (console tape, '
            'probes, display experiments) kept routed; the line names each holder; was ~60; debug kernels',
        ),
        Check(
            'display.timed-ordinary-17',
            'big-display',
            'SwitchDisplay requested: ',
            REPORT,
            process=KERNEL,
            note='on a 21H461 boot (it keeps the ordinary-frame clause, SwitchTimedPresent.h phasedOrdinary): a "-1" bin '
            'and "shown early" above 0 mean its render server stamps the second frame end ahead as 24B119 does, and the '
            'clause skips frame ends there too: drop it for 21H461; all in the 0 bin means its stamps name the next frame end',
        ),
        Check(
            'display.transform-refused',
            'big-display',
            'SwitchDisplay: swap refused: layer ',
            REPORT,
            process=KERNEL,
            regex=r'has transform (?P<transform>\d+) \(format (?P<format>0x[0-9a-f]+), (?P<size>\d+x\d+)\)',
            show=('transform', 'format', 'size'),
            source='drivers/NativeMobileDisplay/NativeLegacyDisplay.cpp (noteTransformRefused)',
            note='24B119 publishes rotation and shows every transform: no line. 21H461 publishes none and refuses a '
            'transformed layer as before: each line is a transform word its render server sent anyway, once per word',
        ),
        Check(
            'display.vblank-phase-gone',
            'lost-work-3',
            (
                'V_PULSE2 reached the CPU',
                'no DC A V_PULSE2',
                'V_PULSE2 never reached the CPU',
                'DC A timing reads V_BLANK line',
            ),
            process=KERNEL,
            source='drivers/NativeMobileDisplay/NativeLegacyDisplay.cpp (lines deleted with the pacing phase)',
            note='the V_BLANK phase and its V_PULSE2 lines left the debug pacing line: one means an older kernel',
        ),
        Check(
            'display.panel-vblank',
            'r32-hwaudit',
            'step 4 ran outside vertical blanking',
            process=KERNEL,
            source='drivers/SwitchBrightness/TegraPanel.cpp',
        ),
        Check(
            'display.panel-dsi',
            'r32-hwaudit',
            'DSI line buffer over/underflow',
            process=KERNEL,
            source='drivers/SwitchBrightness/TegraPanel.cpp',
        ),
        Check(
            'display.als',
            'r32-hwaudit',
            'SwitchALS: started',
            'last(us) >= 116662',
            process=KERNEL,
            regex=r'a sample every (?P<us>\d+) us',
            source='drivers/SwitchBrightness/SwitchALS.cpp',
        ),
        Check(
            'display.thermal-nits',
            'r32-color',
            'Failed to find nit params',
            REPORT,
            process='thermalmonitord',
            note='open; was ~86/10 min',
        ),
        Check('display.thermal-iomfb', 'r32-color', 'IOMFB failure', REPORT, process='thermalmonitord'),
        Check(
            'display.sbim',
            'r104-sbim',
            'EDRServerEnableSBIM: IORegistryEntrySetCFProperty()',
            process='backboardd',
            regex=r'=> (?P<code>0x[0-9a-f]+)',
            where='code != 3758097095',
            show=('code',),
            source='drivers/NativeMobileDisplay/NativeLegacyDisplay.cpp (setProperties, SwitchSBIM.h)',
            note='libEDR setting enableSBIM on the framebuffer while EDR is engaged (iOS 27). kIOReturnUnsupported '
            "(0xe00002c7, 3758097095) is J181's answer for a display without SBIM statistics: libEDR logs it once and "
            "stops asking. Boot 15: kIOReturnBadArgument (0xe00002c2) x13, from the family's own setProperties",
        ),
    ],
    'media': [
        Check(
            'media.nvjpg-decodes',
            'r32-media',
            'TegraNVJPG: ',
            'sum(decodes) > 0',
            process=KERNEL,
            regex=r'TegraNVJPG: \d+s decodes=(?P<decodes>\d+) refused=(?P<refused>\d+)',
            source='drivers/TegraNVJPG/TegraNVJPGUserClient.cpp',
        ),
        Check(
            'media.nvjpg-refused',
            'r32-media',
            'TegraNVJPG: ',
            'sum(refused) == 0',
            process=KERNEL,
            regex=r'TegraNVJPG: \d+s decodes=(?P<decodes>\d+) refused=(?P<refused>\d+)',
            source='drivers/TegraNVJPG/TegraNVJPGUserClient.cpp',
            note='was 45 in 10 min',
        ),
        Check(
            'media.nvjpg-refusals',
            'r32-media',
            'TegraNVJPG: decode refused',
            REPORT,
            process=KERNEL,
            regex=r'refused[^:]*: (?P<why>.+)',
            show=('why',),
        ),
        Check(
            'media.vic-pitch',
            'r32-media',
            'IOSurfaceAccelerator transform refused',
            process=KERNEL,
            regex=r'^TegraVIC: [^\[]+\[\d+\] row pitch',
            source='drivers/TegraVIC/TegraVICUserClient.cpp',
        ),
        Check(
            'media.vic-colour-refusals',
            'r32-media',
            'TegraVIC: ',
            REPORT,
            process=KERNEL,
            regex=r'^TegraVIC: (?P<who>[^\[]+)\[\d+\] (?P<why>(?:gamut|primaries|transfer function) change[^:]*): ',
            show=('who', 'why'),
            source='drivers/TegraVIC/TegraVICColor.h',
            note='a colour change VIC refuses, which its caller then converts some other way: a detached or cloned '
            'copy Core Animation asks for every frame shows here by its process',
        ),
        Check(
            'media.vic-stats',
            'r32-media',
            'TegraVIC: ',
            REPORT,
            process=KERNEL,
            regex=r'TegraVIC: \d+s jobs=(?P<jobs>\d+) ops=\d+ refused=(?P<refused>\d+)',
            show=('refused',),
            source='drivers/TegraVIC/SwitchVICStats.h',
        ),
        Check(
            'media.host1x-channel-counters',
            'measure',
            'TegraHost1x: ',
            'min(vic) > 0',
            process=KERNEL,
            regex=r'^TegraHost1x: \d+s NVDEC/VIC/NVENC/NVJPG/DC .*? clocked=\d+/(?P<vic>\d+)/\d+/\d+/\d+us '
            r'stalled=\d+/(?P<vic_stalled>\d+)/',
            source='drivers/TegraHost1x/SwitchHost1xGatherStats.h',
            note="a channel's tick counter counts every host1x clock (TRM 14.4.4); VIC clocked 0 in a window means "
            'the counters never started, and then its stalled share means nothing',
        ),
        Check(
            'media.idle-power',
            'r32-media',
            ': idle power off: ',
            REPORT,
            process=KERNEL,
            regex=(
                r'(?P<engine>Tegra\w+): idle power off: gates=(?P<gates>\d+) ungates=(?P<ungates>\d+) '
                r'resume=(?P<resume>\d+)us max=(?P<max>\d+)us'
            ),
            show=('engine', 'gates', 'ungates', 'resume', 'max'),
            source='kits/SwitchEngineGate/SwitchEngineGate.h',
            note='DEVELOPMENT kernels: VIC, NVDEC, NVJPG and NVENC idle power-off cycles and power-on latency (L968)',
        ),
        Check(
            'media.idle-power-failures',
            'r32-media',
            ('power-on FAIL', 'idle power-off refused by the hardware'),
            process=KERNEL,
            regex=r'Tegra(?:VIC|NVDEC|NVJPG|NVENC): ',
            show=('message',),
            source='kits/SwitchEngineGate/SwitchEngineGate.h',
            note='a power-on that fails wedges the engine for the boot; a refused power-off turns gating off',
        ),
        Check(
            'media.nvenc-e3-ran',
            'r32-media',
            'TegraNVENC: E3 ',
            REPORT,
            process=KERNEL,
            source='drivers/TegraNVENC/TegraNVENCSelfTest.cpp',
        ),
        Check(
            'media.nvenc-e3',
            'r32-media',
            'E3 FAIL',
            process=KERNEL,
            regex='TegraNVENC',
            needs='media.nvenc-e3-ran',
            show=('message',),
            source='drivers/TegraNVENC/TegraNVENCSelfTest.cpp',
            note='P picture included; was every boot',
        ),
        Check('media.nvdec-arena', 'r32-media', 'no room in the NVDEC arena', REPORT),
        Check('media.hevc-main10', 'r32-media', 'HEVC Main 10 clip check failed', REPORT, process=KERNEL),
    ],
    'usb': USB,
    'power': [
        Check(
            'sleep.durable-mark',
            'r30-sleep',
            'SwitchPowerTrail: durable mark: ',
            TIMELINE,
            process=KERNEL,
            source='diagnostics/switch/SwitchPowerTrail.c log_durable',
            note='the step the last boot stopped after (SwitchSleepSteps.h)',
        ),
        Check(
            'sleep.colour-after-wake',
            'r32-color',
            ('SwitchDisplay: colour ', 'SwitchSuspend: ', 'SwitchPower: '),
            TIMELINE,
            process=KERNEL,
            regex='colour|wake|sleep|SC7',
            source='drivers/SwitchSuspend/SwitchWake.cpp, drivers/NativeMobileDisplay/TegraDisplayColor.cpp',
            note='colour lines re-appear after each wake when the CMU was on',
        ),
        Check(
            'clock.monotonic-locationd',
            'r33-platform',
            'no mib to monotonic clock conversion',
            process='locationd',
            note='was x169/10 min',
        ),
        Check('clock.monotonic-rate', 'r33-platform', 'no mib to monotonicclock_rate_usecs conversion'),
        Check(
            'power.se-engines',
            'r32-hwaudit',
            'TegraSE: on the engines: ',
            REPORT,
            process=KERNEL,
            regex=r'on the engines: (?P<on>\w+) of (?P<of>\w+)',
            show=('on', 'of'),
            source='drivers/TegraSE/TegraSE.cpp',
            note='on == of: every algorithm on both engines',
        ),
        Check(
            'power.se-wrong-answers',
            'r32-hwaudit',
            'wrong known answers',
            process=KERNEL,
            needs='power.se-engines',
            source='drivers/TegraSE/TegraSE.cpp',
        ),
        Check(
            'power.thermal-temperature',
            'r33-platform',
            'Could not send temperature',
            REPORT,
            process='thermalmonitord',
            note='open; was x268/10 min',
        ),
        Check(
            'power.thermal-pressure',
            'r116-sched',
            'Thermal pressure level',
            REPORT,
            process='thermalmonitord',
            regex=r'Thermal pressure level (?P<pressure>\d+) thermal level (?P<level>\d+)',
            show=('pressure', 'level'),
            note='boot 15: 10 at 10 min, 20 (level 4) at 14 min, from a 51.82 C tcal offset; nominal at idle',
        ),
        Check(
            'power.display-tsfd',
            'r116-sched',
            'SwitchDisplay: display temperature',
            'max(c) < 60',
            process=KERNEL,
            regex=r'display temperature (?P<c>-?[\d.]+) C from thermalmonitord',
            source='drivers/NativeMobileDisplay/NativeLegacyDisplay.cpp',
            note='thermalmonitord CGCenterSkin (TSFD); boot 15 read 83.68 C with the PCB at 33 C',
        ),
        Check('power.sfi', 'r33-platform', 'system_set_sfi_window', REPORT, process='dasd'),
        Check('power.nvram-sync', 'r33-platform', 'serializeVariables failed', REPORT, process=KERNEL),
    ],
    'boot': [
        Check('boot.springboard', 'r27-vm16k', 'Dismissing boot logo', 'count > 0', process='backboardd'),
        Check('boot.page-sizes', 'r27-vm16k', 'incompatible page sizes'),
        Check(
            'boot.prefetch',
            'r27-vm16k',
            'SwitchBootPrefetch: ',
            REPORT,
            process=KERNEL,
            regex=r'^SwitchBootPrefetch: (?!\d+ MiB paged in ahead)',
            source='kernel/switch/vm/prefetch.c',
            note='debug kernels log list save and errors; release kernels log errors and no-list boots only '
            '(silent on a healthy replay boot)',
        ),
        Check(
            'boot.prefetch-lead',
            'paging',
            'SwitchBootPrefetch: ',
            REPORT,
            process=KERNEL,
            regex=r'SwitchBootPrefetch: (?P<replayed>\d+) MiB paged in ahead \((?P<used>\d+) used, '
            r'(?P<reclaimed>\d+) reclaimed unused, lead (?P<lead>\d+) of bound (?P<bound>\d+)\), '
            r'(?P<demand>\d+) MiB of demand reads by volume \((?P<cx>\d+)/(?P<root>\d+)/(?P<data>\d+)\), '
            r'card ms (?P<replay_ms>\d+)/(?P<demand_ms>\d+), requests > 64 KiB replay '
            r'(?P<replay_gt64k>\d+)/(?P<replay_reqs>\d+), demand (?P<demand_gt64k>\d+)/(?P<demand_reqs>\d+)',
            show=(
                'replayed',
                'used',
                'reclaimed',
                'lead',
                'bound',
                'demand',
                'cx',
                'root',
                'data',
                'replay_ms',
                'demand_ms',
                'replay_gt64k',
                'replay_reqs',
                'demand_gt64k',
                'demand_reqs',
            ),
            source='kernel/switch/vm/prefetch.c (debug kernels)',
            note='10 s boot prefetch pacing and request-size split: used/replayed should stay near 1 and '
            'reclaimed unused small',
        ),
        Check(
            'boot.prefs-before-launchd',
            'paging',
            'launchd preferences ready',
            'max(ms) < 150',
            process=KERNEL,
            regex=r'preferences ready \((?P<written>\d+) written, (?P<unchanged>\d+) unchanged, (?P<durable>\d+) '
            r'durable, (?P<ms>\d+) ms\)',
            where='durable == 0',
            show=('written', 'unchanged', 'ms'),
            source='kernel/xnu-*/bsd/kern/kern_exec.c (debug kernels)',
            note="the kernel's Data setup before launchd on boots with no durable change, which sync nothing (boot 2, "
            '22 Nov, synced every boot: 1487 ms); the bound is inferred; NO-DATA when every boot synced: '
            'boot.prefs-synced says why',
        ),
        Check(
            'boot.prefs-synced',
            'paging',
            'launchd preferences ready',
            REPORT,
            process=KERNEL,
            regex=r'(?P<durable>\d+) durable, (?P<ms>\d+) ms\): synced from (?P<first>.+)$',
            show=('first', 'durable', 'ms'),
            source='kernel/xnu-*/bsd/kern/kern_exec.c (debug kernels)',
            note='boots that synced, by their first durable change: a changed override or managed preference, a fresh '
            'Data volume, a panic record, a mode change; the same change on every boot is a write that should be '
            'REDONE, or the OS changing one of our keys',
        ),
        Check(
            'boot.pack-covers-os',
            'cold-boot',
            (
                'SwitchMetal: harvest ',
                'SwitchMetal: in-process state the pack lacks ',
                'a compute state the pack lacks answered by the shader compiler',
            ),
            process='!SwitchHWTest',
            subsystem=GPU_METAL_SUBSYSTEM,
            regex=(
                r'^SwitchMetal: (?:(?:harvest [0-9a-f]{16} 1/\d+ '
                r'|in-process state the pack lacks [0-9a-f]{16} \((?:record|refusal)\): )label='
                r'(?:com\.apple\.coreanimation\.(?P<ca>\S+)|(?P<label>\S+))'
                r'|a (?P<kind>compute state) the pack lacks answered by the shader compiler)'
            ),
            show=('process', 'ca', 'label', 'kind'),
            source='drivers/TegraGM20BMetal/TegraGM20BMetalComplete{,Remote}.mm (debug builds)',
            note='an OS process made a state the pack lacks: each render state by its harvest line (compiled, from '
            "the shader compiler's store or refused) or in-process CA line (table, disk cache or seed), named by its "
            'Core Animation spec (ca) or other label, and each compute state the shader compiler answered; '
            '`logharvest --check` on the pull names them and `logharvest` adds them to the corpus; boot 1 (22 Nov), '
            'before its boot logo: 3 states (shadowed variants, 30 to 61 s each; the last held the logo) and 45 '
            'compute states',
        ),
        Check(
            'boot.ca-no-catch-all',
            'ca-closure',
            ' cag=',
            'max(cag) == 0',
            process='!SwitchHWTest',
            subsystem=GPU_METAL_SUBSYSTEM,
            regex=r'\bgm20b \d+s c=\d+\(.*?\bcag=(?P<cag>\d+)',
            show=('process', 'cag'),
            source='drivers/TegraGM20BMetal/TegraGM20BMetalRates.mm (debug builds)',
            note='no process draws a Core Animation catch-all shader across the boot: both kernels pass '
            'CA_DISABLE_GENERIC_SHADERS=1 to every executable (kern_exec.c native_switch_exec_environment). '
            "SwitchHWTest's are its own: its Core Animation goldens build and draw the generic states from their "
            'descriptors (apps/hwtest/gpu/CACorpus.swift, goldens/ca_24B119.txt)',
        ),
        Check(
            'boot.ca-pack-covers-all',
            'ca-closure',
            (
                'SwitchMetal: harvest ',
                'SwitchMetal: in-process state the pack lacks ',
                ' state the pack lacks ',
            ),
            process='!SwitchHWTest',
            subsystem=GPU_METAL_SUBSYSTEM,
            regex=(
                r'^SwitchMetal: (?:harvest [0-9a-f]{16} 1/\d+ label='
                r'|in-process state the pack lacks [0-9a-f]{16} \((?:record|refusal)\): label='
                r'|\S+: a render (?:variant )?state the pack lacks [0-9a-f]{16} \()'
                r'com\.apple\.coreanimation\.(?P<ca>[^\s)]+)'
            ),
            show=('process', 'ca'),
            source='drivers/TegraGM20BMetal/TegraGM20BMetalStatesMiss.mm, TegraGM20BMetalComplete{,Remote}.mm (debug builds)',
            note='a Core Animation state a process made that the pack lacks: with the catch-all off everywhere, '
            "each one is made at its first draw; `logharvest` adds them to the corpus. SwitchHWTest's are its own "
            'descriptors (CACorpus.swift), left out',
        ),
        Check(
            'boot.pack-pieces',
            'pack-hit',
            (
                'tegra-gm20b: pack image: refused',
                'tegra-gm20b: slow import backboardd ',
                'SwitchMetal: backboardd: pack image ',
                'SwitchMetal: backboardd: pack piece import:',
            ),
            regex=(
                r'^(?:tegra-gm20b: pack image: (?=refused \()'
                r'|tegra-gm20b: slow import backboardd (?=(?:16|32|48|64) KiB read-only surface 0:)'
                r'|SwitchMetal: backboardd: pack (?=image (?:refused|map failed|mismatch)|piece import: tier \d+))'
                r'(?P<detail>refused \([^)]+\)|(?:16|32|48|64) KiB read-only surface 0'
                r'|image (?:refused|map failed|mismatch)[^:]*|piece import: tier \d+)'
            ),
            show=('process', 'detail'),
            source='drivers/TegraGM20B/SwitchGpuPackImage.cpp, drivers/TegraGM20B/gpu_stats.c, '
            'drivers/TegraGM20BMetal/gpu.cpp',
            note='backboardd runs tier-0 states from the shared pack window with zero slow read-only pack-piece '
            'imports and no pack-image refusal or per-piece placement',
        ),
        Check(
            'pack.tier1-uses',
            'pack-hit',
            'SwitchMetal: tier-1 pack state ',
            REPORT,
            process='!SwitchHWTest',
            subsystem=GPU_METAL_SUBSYSTEM,
            regex=(
                r'^SwitchMetal: tier-1 pack state (?P<fast>[0-9a-f]{16}) (?P<name>[0-9a-f]{16}) '
                r'in (?P<proc>\S+): (?P<pieces>\d+) pieces, card=(?P<card>\d+)'
            ),
            show=('process', 'name', 'pieces', 'card'),
            source='drivers/TegraGM20BMetal/TegraGM20BMetalStatesCost.mm (debug builds)',
            note='OS states drawn from tier 1 of the pack (first use per process, pieces imported and cold card '
            'pages before import); run `bazel run //tools/gpu:logharvest` on the pull to promote them into '
            'corpus.log so the next pack places them in tier 0',
        ),
        Check(
            'compiler.library-time',
            'compiler-speed',
            'SwitchShaderCompiler: made in',
            'max(ms) < 100',
            process='SwitchShaderCompiler',
            subsystem=GPU_METAL_SUBSYSTEM,
            regex=r' libraries (?P<ms>\d+) ms',
            show=('ms',),
            source='drivers/TegraGM20BMetal/compiler/compiler_debug.mm (debug builds)',
            note='a job read its libraries for over 100 ms (an inferred bound): a system library is mapped and parsed '
            'by its function list once per compiler process; boot 1 spent 2.2 s per MPS facts request copying and '
            'hashing an 84 MB metallib',
        ),
        Check(
            'compiler.ui-waiter-served-below-ui',
            'cold-boot',
            '(UI, by the shader compiler;',
            'count == 0',
            subsystem=GPU_METAL_SUBSYSTEM,
            regex=r'\(UI, by the shader compiler;.* at priority (?P<priority>\d+)',
            where='priority < 47',
            show=('process', 'priority'),
            source='drivers/TegraGM20BMetal/TegraGM20BMetalCompleteRemote.mm (debug builds)',
            note="a user-interactive thread's compile answered below its priority (47): the compiler's task holds "
            'user-initiated at most, and only a synchronous waiter pushing the worker (a turnstile, as a sync XPC '
            "message pushes Apple's MTLCompilerService) lifts it; boot 1: 36",
        ),
        Check(
            'boot.display-query-refused',
            'widgets',
            'CoreAnimation: Unable to query displays from server',
            show=('process',),
            source='QuartzCore 24B119 query_displays (0x1843d6e84): its line before abort(), kept in every build',
            note="backboardd answers another process's display query 0xfb294002 until its window server is set up, "
            'and QuartzCore aborts a client still refused after 5 s; boot 2 (22 Nov): chronod; saved reports 8-18 '
            'Nov: chronod, contextstored, replicatord, callservicesd. A crash-report count misses an abort with none',
        ),
        Check(
            'boot.window-server-ready',
            'widgets',
            'window server ready in ',
            'max(s) < 5',
            process='backboardd',
            regex=r'window server ready in (?P<s>[\d.]+)s',
            source="backboardd's own startup line (com.apple.BackBoard:Common)",
            note="QuartzCore's client budget for a display query (query_displays: 5 s); necessary, not sufficient, "
            'since a client can ask before the window server starts; boot 2: 21.7462 s',
        ),
        Check(
            'widgets.timeline-watchdog',
            'widgets',
            'Watchdog provision violated for getTimelines',
            process='chronod',
            regex=r'\[(?P<session>[\w.]+)-[0-9A-F]{12}\] Session operation: `getTimelines\(\d+\)` error result',
            show=('session',),
            source="chronod's session log (com.apple.chrono:session), boot 2",
            note='a widget extension that did not return its timeline within its session budget (measured: 30 s an '
            'entry at Default QoS, 45 s at Utility) is killed; boot 2: 6 (Music, Stocks, News, Maps, Weather x2)',
        ),
    ],
    'refusals': [
        Check(
            'refusal.compiler-reason',
            'compiler-speed',
            ' refused:',
            process='SwitchShaderCompiler',
            subsystem=REFUSAL_SUBSYSTEM,
            regex=r' refused:\s*$',
            show=('process',),
            source='drivers/TegraGM20BMetal/compiler/compiler_request.mm (refusalLine)',
            note='a shader compiler refusal line that names no reason; boot 2: two libraries of front end request type '
            "13 (the front end's log was the library entry's, never the line's)",
        ),
        Check(
            'refusal.bytesnocopy',
            'r119-rawgaps',
            'texture.bytesnocopy',
            subsystem=REFUSAL_SUBSYSTEM,
            note='a nil no-copy texture leaves a compressed image undrawn (Core Animation keeps no copy)',
            source='drivers/TegraGM20BMetal/TegraGM20BMetalNoCopy.mm',
        ),
        Check(
            'refusal.user',
            'r33-platform',
            ']',
            REPORT,
            subsystem=REFUSAL_SUBSYSTEM,
            regex=r'^(?P<who>[^\[]+)\[\d+\] (?P<reason>[^:]+): ',
            show=('who', 'category', 'reason'),
            source='kits/SwitchRefusal/SwitchRefusal.c',
        ),
        Check(
            'refusal.kernel',
            'r33-platform',
            ']',
            REPORT,
            process=KERNEL,
            level='error',
            regex=r'^(?P<domain>[A-Za-z][\w.-]*): (?P<who>[^\s\[]+)\[\d+\] (?P<reason>[^:]+): ',
            show=('who', 'domain', 'reason'),
            source='kits/SwitchRefusal/SwitchRefusal.c (kernel default log)',
        ),
        Check(
            'gm20b.failed',
            'failed-counts',
            'a command buffer failed',
            subsystem=REFUSAL_SUBSYSTEM,
            level='error',
            regex=FAILED_LINE.format(who=r'(?!SwitchHWTest\w*\[)[^\[]+'),
            show=('who', 'predicate', 'code'),
            during=KILL_WINDOWS,
            excusable=KILLED_FAILURE,
            source=FAILED_SOURCE,
            note='every predicate that failed a command buffer, per process (one line a process and predicate, '
            "category gm20b.failed): SpringBoard, backboardd, WebKit's GPU process and every other app or daemon; HW "
            "Test's own (SwitchHWTest, SwitchHWTest27e) are gm20b.failed-hwtest. A kill's line (none: code 3 with a "
            'GPU '
            "address fault's description, 1 or 2 with Foundation's) inside the window of a HW Test test that killed "
            "resident clients on purpose (hwtest.kill-windows) is that test's",
        ),
        Check(
            'gm20b.killed',
            'hwtests6',
            'failed: the kernel killed its channel',
            process='!SwitchHWTest',
            subsystem=GPU_METAL_SUBSYSTEM,
            level='error',
            regex=r'^SwitchMetal: command buffer \d+ failed: the kernel killed its channel \(error (?P<error>\d+), ',
            show=('process', 'error'),
            during=KILL_WINDOWS,
            source='drivers/TegraGM20BMetal/TegraGM20BMetalFinish.mm completionLoop',
            note='each command buffer of another process the kernel killed in flight, one line each in every build '
            "(gm20b.failed logs a process's first failure of each code alone, so a kill after an excused one shows "
            'here); inside the window of a HW Test test that kills resident clients on purpose (hwtest.kill-windows): '
            "that test's",
        ),
        Check(
            'gm20b.nocopy-tiled-hwtest',
            'lost-work-3',
            'whose pages hold its texels in GOBs: no buffer',
            subsystem=GPU_METAL_SUBSYSTEM,
            level='error',
            regex=r'^SwitchMetal: SwitchHWTest\w*: newBufferWithBytesNoCopy over \d+ bytes at \S+: they lie in an '
            r'IOSurface '
            r'this process imported block-linear',
            per=READBACK_RUNS,
            per_count='2',
            source='drivers/TegraGM20BMetal/TegraGM20BMetalDevice.mm',
            note='each gpu.gm20b.readback_routes run asks for two no-copy buffers over its block-linear surface (all '
            'its '
            'pages, one page of them): two nils, a line each. A run whose surface was not block-linear '
            '(surface_cpu_layout in its report) reads 0 here',
        ),
        Check(
            'refusal.buf-surface-tiled-hwtest',
            'lost-work-3',
            'buf.surface.tiled',
            subsystem=REFUSAL_SUBSYSTEM,
            level='error',
            regex=r'^SwitchHWTest\w*\[\d+\] buf\.surface\.tiled: newBufferWithIOSurface: of IOSurface \d+, ',
            per=READBACK_RUNS,
            per_count='1',
            source='drivers/TegraGM20BMetal/TegraGM20BMetalDevice.mm',
            note='each gpu.gm20b.readback_routes run asks newBufferWithIOSurface: twice of one block-linear surface: '
            'two nils, one line (once a surface)',
        ),
        Check(
            'refusal.texture-unreached-hwtest',
            'ds3',
            'texture.cpu.unreached',
            subsystem=REFUSAL_SUBSYSTEM,
            level='error',
            regex=r'^SwitchHWTest\w*\[\d+\] texture\.cpu\.unreached: (?:replaceRegion|getBytes) of 16x16 at '
            r"\(0, 0\) of block-linear IOSurface \d+: the copy engine's transfer failed: nothing moved",
            per=TRANSFER_FAILED_RUNS,
            per_count='1',
            source='drivers/TegraGM20BMetal/TegraGM20BMetalTextureCpu.mm transferTexture',
            note='each gpu.gm20b.texture_transfer_failed run fails a replaceRegion and a getBytes of one fresh '
            'block-linear surface: one line, the first (once a surface ID)',
        ),
        Check(
            'refusal.tex-decoded-readback-hwtest',
            'decode-upload',
            'tex.decoded_readback',
            subsystem=REFUSAL_SUBSYSTEM,
            level='error',
            regex=r'^SwitchHWTest\w*\[\d+\] tex\.decoded_readback: (?:getBytes|copyFromTexture:toBuffer:) of a format '
            r'16[46] texture: nothing moved',
            per=DECODE_READBACK_RUNS,
            per_count='want',
            source='drivers/TegraGM20BMetal/TegraGM20BMetalDecoded.mm',
            note='a gpu.decode.readback run reads back a 166 (getBytes, then a blit) and a 164 (a blit), which keep no '
            'blocks: one line a format a process, so 2 on its first run in a process and 0 after (its want)',
        ),
        Check(
            'refusal.tex-view-native-hdr-hwtest',
            'decode-upload',
            'tex.view',
            subsystem=REFUSAL_SUBSYSTEM,
            level='error',
            regex=r'^SwitchHWTest\w*\[\d+\] tex\.view: no view of format 222, type \d+, levels \d+, of a \d+x\d+ '
            r'texture of format 204: ',
            per=DECODE_VIEWS_RUNS,
            per_count='view',
            source='drivers/TegraGM20BMetal/TegraGM20BMetalTextureViews.mm',
            note='a gpu.decode.views run asks a 204 texture, which keeps no blocks, for a 222 view: nil and one '
            'line (the owner, 21 Nov), on its first run in a process',
        ),
        Check(
            'refusal.tex-decoded-form-hwtest',
            'decode-upload',
            'tex.decoded_form',
            subsystem=REFUSAL_SUBSYSTEM,
            level='error',
            regex=r'^SwitchHWTest\w*\[\d+\] tex\.decoded_form: no view of format 22[17] of a format 20[39] texture: '
            r"nil, as the identity's Metal makes none",
            per=DECODE_VIEWS_RUNS,
            per_count='form',
            source='drivers/TegraGM20BMetal/TegraGM20BMetalDecodedFamily.mm',
            note="on 21H461 a gpu.decode.views run's 221 and 227 views are nil, as the A10X identity makes no ASTC HDR "
            'texture: one line a process (one key for both), on its first run; none on 24B119',
        ),
        Check(
            TITLE_SCROLL_REPS,
            'probes-frame',
            'SwitchMark: ui.title_scroll.',
            REPORT,
            subsystem='com.brunostjohn.switch.hwtest',
            regex=r'^SwitchMark: ui\.title_scroll\.(?P<rep>back\.\d+|paused\.[1-9]\d*) (?P<ms>\d+) ms',
            show=('rep',),
            source='apps/hwtest/tests/TitleScrollTest.swift',
            note='the repetitions past the first of ui.title_scroll, both arms (paused 1.5 s before each, back to '
            "back); the app's own numbers are on each line",
        ),
        Check(
            'compositor.title-scroll-creations',
            'probes-frame',
            'a state the pack lacks',
            process='backboardd',
            subsystem=GPU_METAL_SUBSYSTEM,
            regex=r'^SwitchMetal: a (?:compute )?state the pack lacks',
            per=TITLE_SCROLL_REPS,
            per_count='0',
            source='drivers/TegraGM20BMetal/TegraGM20BMetalCompleteRemote.mm (debug builds)',
            note='no state made for the title scroll once the first repetition has made them',
        ),
        Check(
            'compositor.title-scroll-imports',
            'probes-frame',
            'SwitchFrameUser: backboardd ',
            process='backboardd',
            subsystem=GPU_METAL_SUBSYSTEM,
            regex=r'^SwitchFrameUser: backboardd cb \d+ .* imp [1-9]\d* ',
            per=TITLE_SCROLL_REPS,
            per_count='0',
            source='drivers/TegraGM20BMetal/plugin/SwitchFrameTimeline.h (debug builds)',
            note="no command buffer of the render server's with a fresh kernel import (imp) in a repetition past the "
            'first: its memory is what the first made. Catch-all draws under 5 ms, zeroed bytes and object-call time '
            'reach no line; the catch-all spans of 5 ms or more are in the HWTEST line (p<n>_generic, b<n>_generic). '
            'SwitchFrameUser is capped at 60 lines a second a process, so a window can miss an import',
        ),
        Check(
            'gm20b.failed-hwtest',
            'failed-counts',
            'a command buffer failed',
            REPORT,
            process='SwitchHWTest',
            subsystem=REFUSAL_SUBSYSTEM,
            level='error',
            regex=FAILED_LINE.format(who='SwitchHWTest'),
            show=('predicate', 'code'),
            source=FAILED_SOURCE,
            note="HW Test's: its tests that expect a failure judge their own predicate and count (FailedCounts)",
        ),
        Check(
            'refusal.mipmaps-state',
            'r119-rawgaps',
            'mipmaps.state',
            subsystem=REFUSAL_SUBSYSTEM,
            note="generateMipmaps of a format the device's pack holds no mip state for (a stale pack) fails its "
            'command buffer, MTLCommandBufferErrorInternal',
            source='drivers/TegraGM20BMetal/TegraGM20BMetalBlitFill.mm',
        ),
        Check(
            'refusal.hwtest-m2v',
            'r119-rawgaps',
            (
                'compute.nokernel',
                'm2v refused its translation',
                'a compute kernel the shader compiler refused',
                'draw.stride_twin',
                'enc.planarrt',
            ),
            process='SwitchHWTest',
            source=(
                'drivers/TegraGM20BMetal/TegraGM20BMetalComplete.mm, TegraGM20BMetalDirect.mm, '
                'TegraGM20BMetalDrawErrors.mm'
            ),
            note='HW Test work the driver refused or sent to m2v: gpu.packed_spare_bits (Core Image over a 98x8 '
            "'p420' surface, 32,8,1 and 32,32,1), gpu.gm20b.kernel_ycbcr_one_plane and "
            'gpu.gm20b.draw_five_dynamic_strides '
            '(draw.stride_twin), none after the compile-path fix; gpu.gm20b.ycbcr_load and gpu.gm20b.reach_shapes '
            '(enc.planarrt), none after the reach fix',
        ),
        Check(
            'refusal.hwtest-blit-once',
            'r119-rawgaps',
            ('blit.invalid', 'blit.undefined'),
            'count >= 1',
            process='SwitchHWTest',
            subsystem=REFUSAL_SUBSYSTEM,
            regex=r'^SwitchHWTest\[(?P<pid>\d+)\] (?P<reason>blit\.(?:invalid|undefined)): (?P<call>\S+) (?P<rule>.+)$',
            show=('pid', 'call', 'rule'),
            source='drivers/TegraGM20BMetal/TegraGM20BMetalBlitRules.mm',
            note='once a process per call and rule (the line names the call, then the rule): every pid/call/rule '
            'group must read x1, after gpu.gm20b.planes_blits and invalid_requests',
        ),
        Check(
            'refusal.compute-view',
            'r126-computeview',
            'compute.view',
            subsystem=REFUSAL_SUBSYSTEM,
            regex=r'^(?P<who>[^\[]+)\[\d+\] compute\.view: ',
            show=('who',),
            source='drivers/TegraGM20BMetal/TegraGM20BMetalCompute.mm',
            note="the driver prints no compute.view line now (raw binds a view of a kernel's texture in its own "
            'format, view.h): any is an old driver on the card',
        ),
    ],
    'io': [
        Check('io.hid-element-values', 'r33-io', 'updateElementValues failed', REPORT, process=KERNEL),
        Check('io.digitizer-transducer', 'r33-io', 'Invalid digitizer transducer', REPORT, process=KERNEL),
        Check(
            'io.orientation-plugin', 'r33-io', 'Switch Device Orientation', REPORT, regex='plugin', show=('process',)
        ),
        Check('io.als-sensor-type', 'r33-io', 'Failed to load ALS sensor type', REPORT, process='backboardd'),
        Check('io.bt-vsc', 'r33-io', 'Stack.VSC status', REPORT, process='bluetoothd'),
        Check(
            'io.osanalytics-xattr', 'r33-platform', 'Error: 93 Attribute not found', REPORT, process='osanalyticshelper'
        ),
        Check('io.securityd-sos', 'r32-cpuhog', 'Source was stale because shmem was null', REPORT, process='securityd'),
    ],
    'sched': [
        Check(
            'sched.stats', 'r116-sched', 'SwitchSched 1/2', REPORT, process=KERNEL, source='kernel/switch/sched/stats.c'
        ),
        Check(
            'sched.failsafe',
            'r116-sched',
            'fail-safe',
            'count == 0',
            process=KERNEL,
            regex=r'(?P<thread>[\w.\-]+)\[\d+\] \d+/\d+ [^;]*?, (?P<runs>\d+) fail-safe',
            show=('thread',),
            needs='sched.stats',
            source='kernel/switch/sched/stats.c',
            note='boot 15: display.primary 96 at 19:15:56, a 1.6 s m2v compile on the display thread (enc.notic)',
        ),
        Check(
            'sched.backboardd-main',
            'r116-sched',
            'SwitchSched 1/2',
            'p99(p99) <= 16384',
            process=KERNEL,
            regex=r'backboardd\.main\[\d+\] \d+/\d+ (?P<mode>\S+) (?P<qos>\S+) \S+: (?P<runs>\d+) runs '
            r'(?P<p50>\d+)/(?P<p99>\d+)/(?P<max>\d+) us',
            where='runs >= 20',
            show=('mode', 'qos'),
            source='kernel/switch/sched/stats.c',
            note="runnable-to-running p99 per 10 s; boot 15 up to 275359 us. TS DF after startup is backboardd's own",
        ),
        Check(
            'sched.backboardd-main-longest',
            'r116-sched',
            'SwitchSched 1/2',
            'max(max) < 250000',
            process=KERNEL,
            regex=r'backboardd\.main\[\d+\] \d+/\d+ (?P<mode>\S+) (?P<qos>\S+) \S+: (?P<runs>\d+) runs '
            r'(?P<p50>\d+)/(?P<p99>\d+)/(?P<max>\d+) us',
            show=('mode', 'qos', 'runs'),
            source='kernel/switch/sched/stats.c',
            note=(
                'the longest runnable-to-running wait of any 10 s window, however few runs it had: on 25 Nov a window '
                'of 2 runs held 9169075 us and one of 12 runs 32555950 us, which the p99 check skips'
            ),
        ),
        Check(
            'sched.kernel-high-cpu',
            'r116-sched',
            'SwitchSched 1/2',
            'p99(ms) < 200',
            process=KERNEL,
            regex=r'thread call kernel-high #\d+ 92 (?P<ms>\d+) ms',
            source='kernel/switch/sched/stats.c',
            note='CPU per 10 s above every IOWorkLoop; boot 15 300-1343 ms, the cryptex completions among it',
        ),
    ],
    'storage': [
        Check(
            'storage.purgeable-supplemental-flags',
            'big-boot',
            'supplemental flags',
            process=KERNEL,
            regex=r'Requested supplemental flags (?P<flags>[0-9a-f]+) are not supported on this volume',
            show=('flags',),
            source='APFS (24B119), boot 2693043C',
            note="APFS refusing a purgeable mark's supplemental flags on a Data volume made without the iOS features "
            '(rocompat 0xc, incompat 0x200); a card whose Data the installer rebuilt reads 0 (O16)',
        ),
        Check(
            'storage.purgeable-mark-unsupported',
            'big-boot',
            'SwitchFsctl: ',
            process=KERNEL,
            regex=r"SwitchFsctl: (?P<who>[^\[]+)\[\d+\] fsctl 0x[0-9a-f]+ \('J' 111\) refused (?P<errno>\d+)",
            where='errno == 45',
            show=('who',),
            source='kernel/switch/vfs/fsctl_diag.c',
            note="APFS's ENOTSUP for a purgeable mark (SpringBoard's SplashBoard snapshots, nsurlsessiond); boot "
            '2693043C: SpringBoard and nsurlsessiond. 0 once the Data volume has its features (O16)',
        ),
        Check(
            'storage.purgeable-mark-compressed',
            'big-boot',
            'SwitchFsctl: ',
            REPORT,
            process=KERNEL,
            regex=r"SwitchFsctl: (?P<who>[^\[]+)\[\d+\] fsctl 0x[0-9a-f]+ \('J' 111\) refused (?P<errno>\d+)",
            where='errno == 22',
            show=('who',),
            source='kernel/switch/vfs/fsctl_diag.c',
            note="APFS's EINVAL for a purgeable mark on a decmpfs-compressed file: SplashBoard's snapshots are written "
            "'lzfse 0' and then compressed, where ImageIO in an app writes 'lzfse 1' (O16's own half, open)",
        ),
        Check(
            'storage.sd-read-rate',
            'r116-sched',
            'SwitchSD: ',
            'last(mib/secs) < 5',
            process=KERNEL,
            regex=r'SwitchSD: \d+ rq (?P<mib>\d+) MiB .*?% of (?P<secs>\d+)s',
            where='secs >= 600',
            source='drivers/NativeSwitchBlock/NativeSwitchBlock.cpp',
            note='MiB read and written per second since the first request; boot 15 25.7 (22688 MiB in 883 s)',
        ),
        Check(
            'storage.cryptex-completion',
            'r116-sched',
            'SwitchCryptex: ',
            REPORT,
            process=KERNEL,
            regex=r'(?P<n>\d+) completions, client (?P<client_us>\d+) us \(max (?P<max_us>\d+) us\); '
            r'copied (?P<kib>\d+) KiB in (?P<copy_us>\d+) us',
            source='drivers/NativeSwitchBlock/SwitchCryptexStats.h',
        ),
        Check(
            'storage.hwtest-indexed-mid-write',
            'hwtest-harness',
            'failed to get metadata',
            process='fileindexerd',
            level='error',
            regex=r'failed to get metadata for',
            per=RUN_WINDOWS,
            per_count='0',
            source='fileindexerd (24B119), com.apple.FileIndexer:daemon',
            note="Spotlight's file indexer finding a file gone before it read it, in a HW Test run: the app writes "
            'what changes while a run goes outside Documents (apps/hwtest/core/AppFiles.swift); boot 2 read 1,861',
        ),
    ],
    'memory': [
        *MEMORY,
        Check(
            'memory.gpu-live',
            'r116-sched',
            'tegra-gm20b: stats2',
            'max(live) < 786432',
            process=KERNEL,
            regex=r'(?P<live>\d+) KiB live in \d+',
            note='GPU KiB live; boot 15 peaked at 1.18 GB (backboardd) with 1.5 GB wired, pushing file pages out',
        ),
    ],
    'joycon': JOYCON,
    'apps': APPS,
    'wifi': [
        Check(
            'wifi.join-asked',
            'r107-wifijoin',
            'SwitchWLAN: wifid asks to join',
            REPORT,
            process=KERNEL,
            source='drivers/SwitchWLAN/SwitchWLANApple80211.cpp',
        ),
        Check(
            'wifi.joined',
            'r107-wifijoin',
            'SwitchWLAN: joined',
            'count >= 1',
            process=KERNEL,
            regex=r"joined '.*' \((?P<security>[^)]+)\) at (?P<mhz>\d+) MHz, (?P<dbm>-?\d+) dBm",
            show=('security', 'mhz', 'dbm'),
            needs='wifi.join-asked',
            source='drivers/SwitchWLAN/SwitchWLAN.cpp',
        ),
        # -100 is a join tapped before its password was given: Settings asks for it and joins again.
        Check(
            'wifi.join-completion-failed',
            'r107-wifijoin',
            'Completed Apple80211AssociateAsync (-',
            process='wifid',
            regex=r'AssociateAsync \((?P<err>-\d+)',
            where='err != -100',
            show=('err',),
            needs='wifi.join-asked',
            note="boot 16: -3902 after the driver joined (ASSOC_DONE without 24B119's join report)",
        ),
        Check(
            'wifi.join-report-unset',
            'r107-wifijoin',
            'join_status:-1431655766',
            process='wifid',
            needs='wifi.join-asked',
            source='drivers/SwitchWLAN/SwitchWLANAssoc.h join_report',
            note='IO80211 read ASSOC_DONE past what en0 posted (its read buffer is filled with 0xaa)',
        ),
        Check(
            'wifi.event-not-posted',
            'r107-wifijoin',
            'not posted:',
            process=KERNEL,
            regex=r'SwitchWLAN: event (?P<code>\d+) \((?P<bytes>\d+) bytes\)',
            show=('code', 'bytes'),
            source='drivers/SwitchWLAN/SwitchWLANApple80211.cpp post_event',
        ),
        # Absent with wifi.en0-output failing: IFF_UP never reached IO80211Controller::enable.
        Check(
            'wifi.en0-up',
            'r133-wifitx',
            'SwitchWLAN: en0 up, its output thread started',
            'count >= 1',
            process=KERNEL,
            needs='wifi.joined',
            source='drivers/SwitchWLAN/SwitchWLANNet.cpp enable',
        ),
        Check(
            'wifi.en0-output',
            'r133-wifitx',
            'SwitchWLAN: data ',
            'max(batches) >= 1',
            process=KERNEL,
            regex=r'en0 (?P<starts>\d+) starts (?P<batches>\d+) batches',
            needs='wifi.joined',
            source='drivers/SwitchWLAN/SwitchWLAN.cpp stats',
            note="boot 18: en0 0 starts in every window; IONetworkInterface's halted start thread was never started",
        ),
        Check(
            'wifi.tx-frames',
            'r133-wifitx',
            'SwitchWLAN: stats ',
            'max(tx) >= 1',
            process=KERNEL,
            regex=r'\), tx (?P<tx>\d+) \(',
            needs='wifi.joined',
            source='drivers/SwitchWLAN/SwitchWLAN.cpp stats',
            note='every frame the radio sent, the key handshake included: wifi.en0-output is en0 alone',
        ),
        Check(
            'wifi.dhcp-bound',
            'r133-wifitx',
            'DHCP en0: BOUND',
            'count >= 1',
            process='configd',
            needs='wifi.joined',
            note='boot 18: INIT retries, then "no server" and a 169.254 address',
        ),
        Check(
            'wifi.connection-id-refused',
            'r133-wifitx',
            ('acknowledge Wi-Fi connection ID', 'APPLE80211_IOC_CONNECTION_ID)failed'),
            process='configd',
            source='drivers/SwitchWLAN/SwitchWLANApple80211.cpp',
            note="boot 18: IPConfiguration's connection ID read and acknowledgement both answered -3903",
        ),
        Check(
            'wifi.dhcp-link-local',
            'r107-wifijoin',
            'LINKLOCAL en0: setting 169.254.',
            process='configd',
            needs='wifi.joined',
            note='no DHCP server answered en0; boot 16 after its join',
        ),
        Check(
            'wifi.ipv6-solicit-failed',
            'r107-wifijoin',
            'RTADV en0: send Router Solicitation: failed',
            process='configd',
            needs='wifi.joined',
            note='boot 16: "No route to host" from the first solicitation after the join',
        ),
    ],
    'audio': AUDIO,
    'battery': BATTERY,
    'motion': MOTION,
    'pretranslated': PRETRANSLATED,
    'm2v-cut': CUT,
    'textures': TEXTURES,
    'dispatch': DISPATCH,
    'gpu-morning': MORNING,
    'hwtest': HWTEST,
    'lockscreen': LOCKSCREEN,
    'protection': PROTECTION,
    'stutter': STUTTER,
    'cpu': CPU,
    'shared-cache': SHARED_CACHE,
    'commit': COMMIT,
    'launch': LAUNCHES,
    'springboard': SPRINGBOARD,
    'boot-observations': OBSERVATIONS,
    **OWED,
    'pack-image': PACK_IMAGE,
}

# The tools/frames lines, pulled with the checks' own query.
FRAME_PREFIX = 'SwitchFrame'
