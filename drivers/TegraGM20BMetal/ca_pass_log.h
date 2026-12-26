// SPDX-License-Identifier: MIT
// DEVELOPMENT: Core Animation's own per-pass log. With its CA_PRINT_OFFSCREENS debug option on, QuartzCore writes one
// line for every destination it prepares (CA::OGL::Context::prepare_destination_, the count its FrameUpdate signpost
// reports), with the reasons the pass is offscreen; a pass onto or straight after a memoryless surface prints only under
// CA_PRINT_MEMORYLESS_OFFSCREENS as well. The options are found by name: an option's index differs between QuartzCore
// builds (CA_DISABLE_DETACHED is 21 on 21H461 and 22 on 24B119). QuartzCore logs the line as a private string, which a
// log archive holds as <private>: the lines are read in the process, by a log hook, and written again in the clear.
// With CA_PRINT_BACKDROPS on as well, where the build has it, CA::OGL::capture_backdrop writes each backdrop capture's
// rectangle, the surface it is copied to and the backdrop's scale, which a pass line has none of.
#pragma once
#include <cstdio>
#include <cstring>

namespace gm20b {

struct CADebugOptions {
    const char *(*name)(unsigned index);   // CAGetDebugOptionEnvVariableName: null past the table's end
    void (*set)(unsigned index, bool on);  // CASetDebugOption
};

inline constexpr unsigned kNoCADebugOption = ~0u;
// More options than any QuartzCore has had (300 on 24B119): where a table with no end stops being read
inline constexpr unsigned kCADebugOptionLimit = 4096;

inline unsigned caDebugOption(const CADebugOptions &ca, const char *wanted)
{
    for (unsigned i = 0; i < kCADebugOptionLimit; ++i) {
        const char *name = ca.name(i);
        if (!name)
            return kNoCADebugOption;
        if (strcmp(name, wanted) == 0)
            return i;
    }
    return kNoCADebugOption;
}

// The pass log's two options on or off, and the backdrop log's with them where this QuartzCore has it. False, with
// none touched, when its table lacks either of the two.
inline bool caPassLog(const CADebugOptions &ca, bool on)
{
    const unsigned offscreens = caDebugOption(ca, "CA_PRINT_OFFSCREENS");
    const unsigned memoryless = caDebugOption(ca, "CA_PRINT_MEMORYLESS_OFFSCREENS");
    const unsigned backdrops = caDebugOption(ca, "CA_PRINT_BACKDROPS");
    if (offscreens == kNoCADebugOption || memoryless == kNoCADebugOption)
        return false;
    // the memoryless option only widens what the other prints: it is set while the other is off
    if (on) {
        ca.set(memoryless, true);
        if (backdrops != kNoCADebugOption)
            ca.set(backdrops, true);
        ca.set(offscreens, true);
    } else {
        ca.set(offscreens, false);
        if (backdrops != kNoCADebugOption)
            ca.set(backdrops, false);
        ca.set(memoryless, false);
    }
    return true;
}

// Core Animation's compute blur chain, which the Switch's cache patch makes its to take on 24B119
// (switch_ui_scale_sites_24B119.h, QuartzCore) and the kernel's environment holds off (kern_exec.c), by Apple's own
// option for it. QuartzCore reads the option where it chooses the path, so the next blur takes the other one. The
// chain alone: the backdrop capture stays the kernel's environment's to hold off. False when this QuartzCore's table
// lacks the option.
inline bool caComputeBlur(const CADebugOptions &ca, bool on)
{
    const unsigned chain = caDebugOption(ca, "CA_DISABLE_COMPUTE_BLUR");
    if (chain == kNoCADebugOption)
        return false;
    ca.set(chain, !on);
    return true;
}

// The driver's own lines in a capture, kept among QuartzCore's and written out with them (tools/devicerun/ca_passes.py
// reads them back): what a capture cannot say of Core Animation's compute pyramid from its pass lines alone.
// A mipmapped texture a kernel may store, as it is made:
inline int caPassTextureFact(char *out, size_t bytes, unsigned long format, unsigned long levels, unsigned long width,
                             unsigned long height, unsigned long usage)
{
    return snprintf(out, bytes, "[switch] texture format %lu levels %lu size %lux%lu usage 0x%lx", format, levels,
                    width, height, usage);
}

// A dispatch over a mipmapped texture at slot 1, the pyramid its kernel stores a level of: the kernel's function, and
// the formats and level counts of what it reads at slot 0 and stores at slot 1 (0 0: none bound)
inline int caPassDispatchFact(char *out, size_t bytes, const char *kernel, unsigned long sourceFormat,
                              unsigned long sourceLevels, unsigned long format, unsigned long levels)
{
    return snprintf(out, bytes, "[switch] dispatch %s source format %lu levels %lu into format %lu levels %lu", kernel,
                    sourceFormat, sourceLevels, format, levels);
}

// A raw submission of a command buffer, as it goes: the textures and buffers of the process that still wait in the
// fresh queue for their first use (made, and named by no submission yet), and those this submission named and took
inline int caPassFreshFact(char *out, size_t bytes, size_t waiting, size_t named)
{
    return snprintf(out, bytes, "[switch] fresh waiting %zu named %zu", waiting, named);
}

// Whether a log message is a pass line: "[<render>][RENDER" or "[<render>][COMPUTE", as prepare_destination_ begins one
inline bool caPassLine(const char *text)
{
    if (*text != '[')
        return false;
    ++text;
    if (*text < '0' || *text > '9')
        return false;
    while (*text >= '0' && *text <= '9')
        ++text;
    if (text[0] != ']' || text[1] != '[')
        return false;
    return strncmp(text + 2, "RENDER", 6) == 0 || strncmp(text + 2, "COMPUTE", 7) == 0;
}

// Whether a log message is one of capture_backdrop's of a capture: "backdrop 0x<id>; update ...", which carries the
// rectangle, the surface and the scale, or "  -> compute ...", what became of a capture tried by compute
inline bool caBackdropLine(const char *text)
{
    if (strncmp(text, "backdrop 0x", 11) == 0)
        return strstr(text, "; update ") != nullptr;
    while (*text == ' ')
        ++text;
    return strncmp(text, "-> compute ", 11) == 0;
}

}  // namespace gm20b
