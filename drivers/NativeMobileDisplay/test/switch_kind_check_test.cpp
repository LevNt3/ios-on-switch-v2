// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <gtest/gtest.h>

#include <filesystem>
#include <string>

#include "bazel/testing/source_text.h"

using switch_ios::test::Block;
using switch_ios::test::CodeText;
using switch_ios::test::SourceText;

namespace {

// metaCast("Name") costs an OSSymbol pool lookup and a class-dictionary lookup under the kernel's global class lock on
// every call; the swap path made eleven of them a submit. Every display source checks kinds by metaclass instead.
TEST(SwitchKindCheck, NoDisplaySourceLooksAClassUpByName)
{
    unsigned read = 0;
    for (const auto &entry : std::filesystem::directory_iterator(switch_ios::test::PackagePath(".."))) {
        const std::string name = entry.path().filename().string();
        if (!entry.is_regular_file() || (entry.path().extension() != ".h" && entry.path().extension() != ".cpp"))
            continue;
        const CodeText code(SourceText("../" + name));
        EXPECT_FALSE(code.has("metaCast(\"")) << name;
        ++read;
    }
    EXPECT_GT(read, 100u);
}

TEST(SwitchKindCheck, IOSurfaceIsLookedUpOnceAndIOMemoryDescriptorNever)
{
    const std::string check = SourceText("../SwitchKindCheck.h");
    const CodeText meta = Block(check, "inline const OSMetaClass *switch_iosurface_meta()");
    EXPECT_TRUE(
        meta.before("__atomic_load_n(&switch_iosurface_meta_cache, __ATOMIC_ACQUIRE);", "getMetaClassWithName"));
    EXPECT_TRUE(meta.has("if (meta)\n        return meta;"));
    EXPECT_TRUE(Block(check, "inline bool switch_is_iosurface(const OSMetaClassBase *object)").has("metaCast(meta)"));
    EXPECT_TRUE(Block(check, "inline bool switch_is_memory_descriptor(const OSMetaClassBase *object)")
                    .has("OSDynamicCast(IOMemoryDescriptor, object)"));
}

}  // namespace
