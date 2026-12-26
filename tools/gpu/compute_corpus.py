"""24B119 offline compute corpus expansion: archive facts, UI/MPS 0-constant facts, and QuartzCore dispatches."""

import re
from pathlib import Path

from tools.gpu.shaders import metallib

KERNEL_STAGE = 2
KERNEL_SPEC = re.compile(r' \| k (\S+) lib=(\S+)(.*?)(?: \| |$)')
CONST_INDEX = re.compile(r'#(\d+):')
CONST_NAME = re.compile(r'(?:^| )([A-Za-z_]\w*):\d+:')
EMPTY_CONST = re.compile(r':\d+:(?: |$)')
QUARTZCORE_LIB = '/System/Library/Frameworks/QuartzCore.framework/default.metallib'

# Archive compute kernels that require Apple4+ imageblocks, runtime storage formats, or unrecorded constants.
ARCHIVE_COMPUTE_EXCLUDED = frozenset(
    {
        (
            '/System/Library/PrivateFrameworks/AppleCVAPhoto.framework/Resources/default.metallib',
            'compositeFixupAndAddNoise',
        ),
        (
            '/System/Library/PrivateFrameworks/AppleCVAPhoto.framework/Resources/default.metallib',
            'fillBackgroundDisparity',
        ),
        ('/System/Library/PrivateFrameworks/CMImaging.framework/default.metallib', 'rwppAffineSolver'),
        ('/System/Library/PrivateFrameworks/CMImaging.framework/default.metallib', 'rwppCornerDetectFirstPass4x4Short'),
        ('/System/Library/PrivateFrameworks/CMImaging.framework/default.metallib', 'rwppCornerResponseShort'),
        ('/System/Library/PrivateFrameworks/CMImaging.framework/default.metallib', 'rwppHomographySolver'),
        ('/System/Library/PrivateFrameworks/CMImaging.framework/default.metallib', 'rwppRigidSolver'),
        ('/System/Library/VideoProcessors/NRFV1.bundle/default.metallib', 'adjustEvmPyramidColor'),
        ('/System/Library/VideoProcessors/NRFV1.bundle/default.metallib', 'kernelFuseEv0s'),
        ('/System/Library/VideoProcessors/NRFV1.bundle/default.metallib', 'mstmsApply'),
    }
)

UI_COMPUTE_LIBRARIES = (
    '/System/Library/CoreImage/PortraitFilters.cifilter/default.metallib',
    '/System/Library/ExtensionKit/Extensions/DynamicBackgroundPosterExtension.appex/default.metallib',
    '/System/Library/ExtensionKit/Extensions/GradientBackgroundPosterExtension.appex/default.metallib',
    '/System/Library/ExtensionKit/Extensions/MercuryPosterExtension.appex/default.metallib',
    '/System/Library/Frameworks/Contacts.framework/default.metallib',
    '/System/Library/Frameworks/CoreImage.framework/default.metallib',
    '/System/Library/Frameworks/MetalPerformanceShaders.framework/Frameworks/MPSCore.framework/default.metallib',
    '/System/Library/Frameworks/MetalPerformanceShaders.framework/Frameworks/MPSImage.framework/default.metallib',
    '/System/Library/Frameworks/MetalPerformanceShaders.framework/Frameworks/MPSMatrix.framework/default.metallib',
    '/System/Library/Frameworks/MetalPerformanceShaders.framework/Frameworks/MPSNDArray.framework/default.metallib',
    '/System/Library/Frameworks/MetalPerformanceShaders.framework/Frameworks/MPSNeuralNetwork.framework/default.metallib',
    '/System/Library/Frameworks/PencilKit.framework/default.metallib',
    '/System/Library/Frameworks/QuartzCore.framework/default.metallib',
    '/System/Library/Frameworks/VideoToolbox.framework/default.metallib',
    '/System/Library/Frameworks/Vision.framework/default.metallib',
    '/System/Library/Frameworks/_RealityKit_SwiftUI.framework/default.metallib',
    '/System/Library/PrivateFrameworks/AvatarKit.framework/default.metallib',
    '/System/Library/PrivateFrameworks/BiometricKitUI.framework/Frameworks/MTLSpline.framework/default.metallib',
    '/System/Library/PrivateFrameworks/ChatKit.framework/default.metallib',
    '/System/Library/PrivateFrameworks/ClockKitUI.framework/default.metallib',
    '/System/Library/PrivateFrameworks/ContactlessReaderUI.framework/default.metallib',
    '/System/Library/PrivateFrameworks/DesignLibrary.framework/default.metallib',
    '/System/Library/PrivateFrameworks/EdgeLight.framework/default.metallib',
    '/System/Library/PrivateFrameworks/FMFindingUI.framework/default.metallib',
    '/System/Library/PrivateFrameworks/HearingTestUI.framework/default.metallib',
    '/System/Library/PrivateFrameworks/LocalAuthenticationPrivateUI.framework/default.metallib',
    '/System/Library/PrivateFrameworks/MentalHealthUI.framework/default.metallib',
    '/System/Library/PrivateFrameworks/NanoUniverse.framework/default.metallib',
    '/System/Library/PrivateFrameworks/NeutrinoCore.framework/default.metallib',
    '/System/Library/PrivateFrameworks/PassKitUI.framework/default.metallib',
    '/System/Library/PrivateFrameworks/PhotoImaging.framework/default.metallib',
    '/System/Library/PrivateFrameworks/PhotosGenerativeServices.framework/default.metallib',
    '/System/Library/PrivateFrameworks/PhotosSpatialMediaCore.framework/default.metallib',
    '/System/Library/PrivateFrameworks/PhotosSpatialMediaEditing.framework/default.metallib',
    '/System/Library/PrivateFrameworks/PhotosensitivityProcessing.framework/default.metallib',
    '/System/Library/PrivateFrameworks/SiriUICore.framework/default.metallib',
    '/System/Library/PrivateFrameworks/Tungsten.framework/default.metallib',
    '/System/Library/PrivateFrameworks/VectorKit.framework/default.metallib',
    '/System/Library/PrivateFrameworks/VisionCore.framework/default.metallib',
    '/System/Library/PrivateFrameworks/VisualIntelligenceCore.framework/default.metallib',
    '/System/Library/PrivateFrameworks/WeatherMaps.framework/WeatherMapsMetalLib.metallib',
    '/System/Library/PrivateFrameworks/WeatherUI.framework/default.metallib',
    '/System/Library/ScreenCaptureKitMetal/ScreenCaptureKitMetal.bundle/default.metallib',
    '/private/var/staged_system_apps/Freeform.app/default.metallib',
    '/private/var/staged_system_apps/Health.app/default.metallib',
    '/private/var/staged_system_apps/PridePosterApp.app/Extensions/PridePosterExtension.appex/default.metallib',
)

# Tile shaders, DynamicCall shaders, and linked-function kernels that cannot be compiled standalone as compute states.
UI_COMPUTE_EXCLUDED = frozenset(
    {
        (
            '/System/Library/Frameworks/MetalPerformanceShaders.framework/Frameworks/MPSImage.framework/default.metallib',
            'reduce_statistics_intermediate',
        ),
        (
            '/System/Library/PrivateFrameworks/NanoUniverse.framework/default.metallib',
            'calliope_bloom_downsample_tsh',
        ),
        (
            '/System/Library/ExtensionKit/Extensions/MercuryPosterExtension.appex/default.metallib',
            'shippou::one::compute',
        ),
        (
            '/System/Library/ExtensionKit/Extensions/MercuryPosterExtension.appex/default.metallib',
            'shippou::two::compute',
        ),
        (
            '/System/Library/ExtensionKit/Extensions/MercuryPosterExtension.appex/default.metallib',
            'shippou::three::compute',
        ),
        (
            '/System/Library/ExtensionKit/Extensions/MercuryPosterExtension.appex/default.metallib',
            'shippou::four::compute',
        ),
    }
)


def _library_functions(
    root: Path, rel: str, cache: dict[str, dict[str, metallib.Function] | None]
) -> dict[str, metallib.Function] | None:
    if rel not in cache:
        path = root / rel.lstrip('/')
        if not path.is_file():
            cache[rel] = None
        else:
            try:
                cache[rel] = {fn.name: fn for fn in metallib.functions(path.read_bytes())}
            except (OSError, ValueError):
                cache[rel] = None
    return cache[rel]


def _required_constants_supplied(fn: metallib.Function, constants: str) -> bool:
    indices = {int(i) for i in CONST_INDEX.findall(constants)}
    names = set(CONST_NAME.findall(constants))
    return all(c.index in indices or c.name in names for c in fn.constants if c.required)


def archive_compute_facts_lines(inventory: str, root: Path) -> list[str]:
    """Return sorted facts-only D lines for device compute archive rows with complete libraries and constants."""
    cache: dict[str, dict[str, metallib.Function] | None] = {}
    out: set[str] = set()
    for row in inventory.splitlines():
        kind, _owner, _source, family, line = row.split('\t')
        if kind != 'compute' or family != 'device':
            continue
        match = KERNEL_SPEC.search(line)
        if not match:
            continue
        name, rel, constants = match.group(1), match.group(2), match.group(3).strip()
        if rel.endswith('/ci_ubershader.metallib') or (rel, name) in ARCHIVE_COMPUTE_EXCLUDED:
            continue
        if constants and EMPTY_CONST.search(constants + ' '):
            continue
        table = _library_functions(root, rel, cache)
        if table is None:
            continue
        fn = table.get(name)
        if fn is None or fn.type != KERNEL_STAGE or not _required_constants_supplied(fn, constants):
            continue
        _, found, tail = line.partition(' form=')
        if not found:
            continue
        out.add(f'D ok=1 tg=0,0,0 edge=0,0,0 threads=0 | form={tail.rstrip()}')
    return sorted(out)


def ui_compute_facts_lines(root: Path) -> list[str]:
    """Return sorted facts-only D lines for 0-required-constant compute kernels across 24B119 UI and MPS libraries."""
    cache: dict[str, dict[str, metallib.Function] | None] = {}
    out: set[str] = set()
    for rel in UI_COMPUTE_LIBRARIES:
        table = _library_functions(root, rel, cache)
        if table is None:
            continue
        for name, fn in table.items():
            if fn.type != KERNEL_STAGE or any(c.required for c in fn.constants):
                continue
            if rel == QUARTZCORE_LIB and name.startswith('tile_'):
                continue
            if (rel, name) in UI_COMPUTE_EXCLUDED:
                continue
            out.add(f'D ok=1 tg=0,0,0 edge=0,0,0 threads=0 | form=f opt=0 | k {name} lib={rel}  |')
    return sorted(out)


def quartzcore_compute_dispatch_lines() -> list[str]:
    """Return real QuartzCore 24B119 Maxwell compute dispatch shapes not covered by the harvested corpus."""
    clear_formats = (
        '80:2:1:1:02030405',
        '81:2:1:1:02030405',
        '115:2:1:1:02030405',
        '550:2:1:1:02030405:xr2p',
        '550:2:1:1:02030405',
        '554:2:1:1:02030405',
    )
    lines = [
        f'D ok=1 tg=32,32,1 edge=1,1,0 threads=1 ib=32,32 tex=0:{fmt} | '
        f'form=d opt=0 max=0 tgm=0 label=com.apple.coreanimation.compute_clear | '
        f'k compute_clear lib={QUARTZCORE_LIB}  |'
        for fmt in clear_formats
    ]
    lines.extend(
        f'D ok=1 tg=16,16,1 edge=0,0,0 threads=0 ib=16,32 '
        f'tex=0:{fmt}:2:{levels}:1:02030405,1:{fmt}:2:{levels}:1:02030405 | '
        'form=d opt=0 max=0 tgm=0 label=com.apple.coreanimation.variable_blur_downsample_compute | '
        f'k variable_blur_downsample_compute lib={QUARTZCORE_LIB}  |'
        for fmt in ('80', '81', '115')
        for levels in range(2, 8)
    )
    lines.extend(
        f'D ok=1 tg=32,32,1 {region} ib=32,32 '
        f'tex=0:{fmt}:2:1:1:02030405,1:{fmt}:2:1:1:02030405 | '
        f'form=d opt=0 max=0 tgm=0 label=com.apple.coreanimation.compute_simd_blur_{radius} | '
        f'k compute_simd_blur_{radius} lib={QUARTZCORE_LIB}  |'
        for radius in (5, 7, 11, 15, 19, 23, 27)
        for fmt in ('80', '81', '115')
        for region in ('edge=0,0,0 threads=0', 'edge=1,1,0 threads=1')
    )
    lines.extend(
        [
            (
                'D ok=1 tg=32,32,1 edge=0,0,0 threads=0 tex=0:80:2:1:1:02030405 | '
                'form=d opt=0 max=0 tgm=0 label=com.apple.coreanimation.compute_apl | '
                f'k compute_apl lib={QUARTZCORE_LIB}  |'
            ),
            (
                'D ok=1 tg=32,32,1 edge=0,0,0 threads=0 tex=0:80:2:1:1:02030405 | '
                'form=d opt=0 max=0 tgm=0 label=com.apple.coreanimation.compute_apl_fast | '
                f'k compute_apl_fast lib={QUARTZCORE_LIB}  |'
            ),
            (
                'D ok=1 tg=256,1,1 edge=0,0,0 threads=0 | '
                'form=d opt=0 max=0 tgm=0 label=com.apple.coreanimation.sum_apl_and_compute_dimming_factor | '
                f'k sum_apl_and_compute_dimming_factor lib={QUARTZCORE_LIB}  |'
            ),
            (
                'D ok=1 tg=16,16,1 edge=0,0,0 threads=0 '
                'tex=0:80:2:1:1:02030405,1:10:2:1:1:02030405,2:30:2:1:1:02030405 | '
                'form=d opt=0 max=0 tgm=0 label=com.apple.coreanimation.rgb_to_420f | '
                f'k rgb_to_420f lib={QUARTZCORE_LIB}  |'
            ),
        ]
    )
    return lines


AMX_COMPUTE_DISPATCHES = (
    ('switch_sgemm_tiled', '16,16,1'),
    ('switch_hgemm_tiled', '16,16,1'),
    ('switch_hgemm_f32out_tiled', '16,16,1'),
    ('switch_blur_h_argb8888', '128,1,1'),
    ('switch_blur_v_argb8888', '16,16,1'),
)


def amx_compute_dispatch_lines(data_dir: Path) -> list[str]:
    """Return dispatch D lines for libSwitchAMX's embedded metallib staged under data_dir."""
    if not data_dir.is_dir():
        return []
    wanted = {name for name, _ in AMX_COMPUTE_DISPATCHES}
    for path in sorted(data_dir.glob('*.metallib')):
        sha = path.stem
        if len(sha) != 64:
            continue
        try:
            fns = metallib.functions(path.read_bytes())
        except (OSError, ValueError):
            continue
        if not fns:
            continue
        names = {fn.name for fn in fns if fn.type == KERNEL_STAGE}
        if wanted.issubset(names):
            return [
                f'D ok=1 tg={tg} edge=0,0,0 threads=0 | form=d opt=0 max=0 tgm=0 label=- | k {name} lib=data:{sha}  |'
                for name, tg in AMX_COMPUTE_DISPATCHES
            ]
    return []
