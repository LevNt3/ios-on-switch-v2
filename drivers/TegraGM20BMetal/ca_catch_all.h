// SPDX-License-Identifier: MIT
// Core Animation's catch-all ("generic") state detection and runtime twin dispatch. QuartzCore names the state's spec
// after "com.apple.coreanimation." (Pipeline::Spec::name): a pipeline segment, then after '_' the fragment segment,
// whose X flags hold g for the catch-all in both builds' name tables (pack/ca/qc-<build>.json).
#pragma once
#include "fetch_order.h"
#include "stats.h"
#include "twin_rule.h"
#include <cstdint>
#include <cstring>
#if SWITCH_METAL_DIAGNOSTICS
#include <pthread.h>
#include <sched.h>
#include <atomic>
#endif

namespace gm20b {

constexpr char kCaLabelPrefix[] = "com.apple.coreanimation.";

inline const char *caLabelSpec(const char *label)
{
    if (!label || strncmp(label, kCaLabelPrefix, sizeof kCaLabelPrefix - 1))
        return nullptr;
    const char *spec = label + sizeof kCaLabelPrefix - 1;
    return *spec ? spec : nullptr;
}

inline bool caCatchAll(const char *label)
{
    const char *spec = caLabelSpec(label);
    if (!spec)
        return false;
    const char *fragment = strchr(spec, '_');
    if (!fragment)
        return false;
    const char *end = strchr(++fragment, '_');
    const char *flags =
        static_cast<const char *>(memchr(fragment, 'X', end ? size_t(end - fragment) : strlen(fragment)));
    for (const char *f = flags ? flags + 1 : end; f && f != end && *f >= 'a' && *f <= 'z'; f++)
        if (*f == 'g')
            return true;
    return false;
}

// Detect Core Animation's generic catch-all shader from its pipeline key string in both debug and release builds.
inline bool caCatchAllKey(const char *keyString)
{
    if (!keyString)
        return false;
    return strstr(keyString, "fc_generic:53:01") != nullptr || strstr(keyString, "fixed_frag_lph_cpf") != nullptr;
}

// Feature-flag snapshot for a catch-all draw: inspects bound 3D color cubes (slots 12..14) and geometry shape so
// PBGRAXm_A2Xghfc / PBGRAXmw_A3Xghfc can take its non-interlock barrier/blend twin whenever it is sound and avoids
// the 50k-instruction pixel-interlock serialization cliff.
struct CaCatchAllDraw {
    FetchDraw shape;
    bool primitiveId = false;
    bool amplified = false;
    bool disjointQuads = false;
    bool hasColorCube3d = false;
    uint64_t areaPixels = 0;
};

template <class Texture> inline bool caHasBoundColorCube3d(const Texture *const bound[], uint32_t texThreeDType)
{
    for (uint32_t slot = 12; slot <= 14; slot++)
        if (bound[slot] && bound[slot]->type == texThreeDType)
            return true;
    return false;
}

// Route catch-all generic draws to their non-interlock twin when drawn as a single quad, a disjoint multi-quad batch
// (at any screen area), or a small mesh where the barrier twin beats the pixel interlock.
constexpr bool caCatchAllPreferTwin(const CaCatchAllDraw &a)
{
    const FetchDraw &d = a.shape;
    if (a.amplified || (d.primitive != 3 && d.primitive != 4))
        return false;
    if (d.indexed && d.primitive == 4 && d.count != 4 && !a.disjointQuads)
        return false;
    if (fetchRefusal(true, a.primitiveId, d) != FetchRefusal::None)
        return false;
    const uint32_t n = triangles(d);
    if (n < 1 || n > kTwinTriangles)
        return false;
    if (a.disjointQuads || n <= kTwinQuadTriangles)
        return a.areaPixels >= kTwinAreaMin;
    return !a.hasColorCube3d && a.areaPixels >= kTwinAreaMin && a.areaPixels <= kTwinMeshAreaMax;
}

#if SWITCH_METAL_DIAGNOSTICS
// Recording threads add and the rates timer reads: a relaxed counter, the order of draws across threads unneeded
inline std::atomic<uint64_t> gCaCatchAllDraws{0};

// Sync render-state creations on fixed-priority threads (Core Animation's SCHED_FIFO render server) and their longest
// wall time in microseconds: relaxed atomics read by the rates timer, cross-thread ordering unneeded
inline std::atomic<uint64_t> gRenderSyncCreations{0};
inline std::atomic<uint64_t> gRenderSyncMaxUs{0};

// Distinct Core Animation labels answered in process (table, disk cache, or seed) logged this process
inline std::atomic<uint64_t> gInProcessCaLogged{0};

inline bool isFixedPriorityThread()
{
    int policy = SCHED_OTHER;
    sched_param param{};
    return pthread_getschedparam(pthread_self(), &policy, &param) == 0 && policy != SCHED_OTHER;
}

inline void recordRenderSyncCreation(uint64_t wallUs)
{
    gRenderSyncCreations.fetch_add(1, std::memory_order_relaxed);
    uint64_t prev = gRenderSyncMaxUs.load(std::memory_order_relaxed);
    while (wallUs > prev && !gRenderSyncMaxUs.compare_exchange_weak(prev, wallUs, std::memory_order_relaxed)) {
    }
}

inline void noteRenderSyncCreation(uint64_t wallUs)
{
    if (isFixedPriorityThread())
        recordRenderSyncCreation(wallUs);
}
#endif

}  // namespace gm20b
