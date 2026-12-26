// Both trees' secondary-core start and warm C7 resume leave EL2 with MDCR_EL2.HPMN = PMCR_EL0.N, as bl31 hands the
// primary core over. HPMN 0 left EL1 the cycle counter alone after a core's first C7, so every thread's instruction
// count (recount, thread_selfcounts, UIKit's per-cycle reading) stopped while its cycles went on.
#include <gtest/gtest.h>

#include <string>

#include "bazel/testing/source_text.h"

using switch_ios::test::Between;
using switch_ios::test::SourceText;

namespace {

size_t Count(const std::string &text, const std::string &word)
{
    size_t n = 0;
    for (size_t at = text.find(word); at != std::string::npos; at = text.find(word, at + word.size())) {
        ++n;
    }
    return n;
}

TEST(XnuEl2PmuHandoffSource, EveryEl2EntryHandsEl1AllEventCounters)
{
    for (const char *tree : {"xnu-12377.121.6", "xnu-10063.141.1"}) {
        SCOPED_TRACE(tree);
        const std::string start = SourceText(std::string("../") + tree + "/osfmk/arm64/start.s");
        const std::string macro = Between(start, ".macro SWITCH_EL2_PMU_HANDOFF scratch", ".endmacro");

        EXPECT_EQ(Count(start, "msr MDCR_EL2, xzr"), 0u);
        EXPECT_NE(macro.find("mrs \\scratch, PMCR_EL0"), std::string::npos);
        EXPECT_NE(macro.find("ubfx \\scratch, \\scratch, #11, #5"), std::string::npos);
        EXPECT_NE(macro.find("msr MDCR_EL2, \\scratch"), std::string::npos);
        EXPECT_EQ(Count(start, "msr MDCR_EL2"), 1u) << "MDCR_EL2 is written only by SWITCH_EL2_PMU_HANDOFF";
        EXPECT_EQ(Count(Between(start, "Lswitch_secondary_record_entry:", "Lswitch_secondary_warm:"),
                        "SWITCH_EL2_PMU_HANDOFF x1"),
                  1u);
        EXPECT_EQ(Count(Between(start, "Lswitch_secondary_warm:", "Lswitch_secondary_warm_el1:"),
                        "SWITCH_EL2_PMU_HANDOFF x1"),
                  1u);
    }
}

}  // namespace
