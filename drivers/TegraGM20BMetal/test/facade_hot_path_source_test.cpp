// SPDX-License-Identifier: MIT
// Guards against hot-path regressions on the Metal facade and submit thread uncovered during backboardd profiling.
#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <cctype>
#include <string>
#include <string_view>
#include <vector>

#include "bazel/testing/source_text.h"

using switch_ios::test::Between;
using switch_ios::test::Block;
using switch_ios::test::Body;
using switch_ios::test::CodeText;
using switch_ios::test::SourceText;
using testing::HasSubstr;
using testing::Not;

namespace {

bool isIdentChar(char c)
{
    return std::isalnum(static_cast<unsigned char>(c)) || c == '_';
}

std::string stripNoise(std::string_view src)
{
    const std::vector<bool> code = switch_ios::test::source_text_detail::CodeMask(src);
    std::string out;
    out.reserve(src.size());
    bool lineStart = true;
    bool inDirective = false;
    for (size_t i = 0; i < src.size(); ++i) {
        const char c = src[i];
        if (c == '\n') {
            if (!inDirective || i == 0 || src[i - 1] != '\\') {
                inDirective = false;
                lineStart = true;
            }
            out += '\n';
            continue;
        }
        if (!code[i]) {
            if (!inDirective)
                out += ' ';
            continue;
        }
        if (lineStart && c == '#') {
            inDirective = true;
            lineStart = false;
            continue;
        }
        if (!std::isspace(static_cast<unsigned char>(c)))
            lineStart = false;
        if (!inDirective)
            out += c;
    }
    return out;
}

std::string rawBlockBody(const std::string &clean, std::string_view head)
{
    for (size_t pos = clean.find(head); pos != std::string::npos; pos = clean.find(head, pos + head.size())) {
        size_t parens = 0;
        size_t open = pos + head.size();
        for (; open < clean.size(); ++open) {
            if (clean[open] == '(')
                ++parens;
            else if (clean[open] == ')' && parens > 0)
                --parens;
            else if (parens == 0 && (clean[open] == '{' || clean[open] == ';'))
                break;
        }
        if (open == clean.size() || clean[open] == ';')
            continue;
        size_t depth = 0;
        for (size_t i = open; i < clean.size(); ++i) {
            if (clean[i] == '{')
                ++depth;
            else if (clean[i] == '}' && --depth == 0)
                return clean.substr(open + 1, i - open - 1);
        }
        return {};
    }
    return {};
}

bool startsWithKeyword(std::string_view text, size_t at, std::string_view kw)
{
    if (at + kw.size() > text.size() || text.compare(at, kw.size(), kw) != 0)
        return false;
    return at + kw.size() == text.size() || !isIdentChar(text[at + kw.size()]);
}

void collectDeclaratorNames(std::string_view decl, std::vector<std::string> &out)
{
    size_t angle = 0, brace = 0, paren = 0, bracket = 0;
    size_t partStart = 0;
    const auto flushPart = [&](size_t partEnd) {
        size_t a = 0;
        std::string lastIdent;
        for (size_t k = partStart; k < partEnd; ++k) {
            const char c = decl[k];
            if (c == '<') {
                ++a;
                continue;
            }
            if (c == '>' && a > 0) {
                --a;
                continue;
            }
            if (a > 0)
                continue;
            if (c == '=' || c == '{' || c == '[')
                break;
            if (isIdentChar(c) && !std::isdigit(static_cast<unsigned char>(c))) {
                const size_t start = k;
                while (k + 1 < partEnd && isIdentChar(decl[k + 1]))
                    ++k;
                lastIdent.assign(decl.substr(start, k - start + 1));
            }
        }
        if (!lastIdent.empty() && lastIdent.back() == '_')
            out.push_back(std::move(lastIdent));
    };
    for (size_t i = 0; i < decl.size(); ++i) {
        const char c = decl[i];
        if (c == '<')
            ++angle;
        else if (c == '>' && angle > 0)
            --angle;
        else if (c == '{')
            ++brace;
        else if (c == '}' && brace > 0)
            --brace;
        else if (c == '(')
            ++paren;
        else if (c == ')' && paren > 0)
            --paren;
        else if (c == '[')
            ++bracket;
        else if (c == ']' && bracket > 0)
            --bracket;
        else if (c == ',' && angle == 0 && brace == 0 && paren == 0 && bracket == 0) {
            flushPart(i);
            partStart = i + 1;
        }
    }
    flushPart(decl.size());
}

std::vector<std::string> extractClassDataMembers(std::string_view header, std::string_view classHead)
{
    const std::string body = rawBlockBody(stripNoise(header), classHead);
    std::vector<std::string> members;
    for (size_t i = 0; i < body.size();) {
        while (i < body.size() && std::isspace(static_cast<unsigned char>(body[i])))
            ++i;
        if (i >= body.size())
            break;
        if (startsWithKeyword(body, i, "public") || startsWithKeyword(body, i, "private") ||
            startsWithKeyword(body, i, "protected")) {
            const size_t colon = body.find(':', i);
            i = colon == std::string::npos ? body.size() : colon + 1;
            continue;
        }
        if (startsWithKeyword(body, i, "struct") || startsWithKeyword(body, i, "class") ||
            startsWithKeyword(body, i, "union") || startsWithKeyword(body, i, "enum")) {
            size_t depth = 0;
            while (i < body.size()) {
                if (body[i] == '{')
                    ++depth;
                else if (body[i] == '}' && depth > 0)
                    --depth;
                else if (body[i] == ';' && depth == 0) {
                    ++i;
                    break;
                }
                ++i;
            }
            continue;
        }
        const size_t start = i;
        bool isMethod = false;
        bool sawInit = false;
        size_t brace = 0, paren = 0;
        while (i < body.size()) {
            const char c = body[i];
            if (brace == 0 && paren == 0) {
                if (c == '(' && !sawInit)
                    isMethod = true;
                else if ((c == '=' || c == '{') && !isMethod)
                    sawInit = true;
            }
            if (c == '(') {
                ++paren;
            } else if (c == ')' && paren > 0) {
                --paren;
            } else if (c == '{') {
                ++brace;
            } else if (c == '}' && brace > 0) {
                --brace;
                if (brace == 0 && isMethod) {
                    ++i;
                    break;
                }
            } else if (c == ';' && brace == 0 && paren == 0) {
                if (!isMethod)
                    collectDeclaratorNames(std::string_view(body).substr(start, i - start), members);
                ++i;
                break;
            }
            ++i;
        }
    }
    return members;
}

bool statementHasAssignment(std::string_view code, size_t from)
{
    for (size_t k = from; k < code.size() && code[k] != ';'; ++k) {
        if (code[k] == '=') {
            const bool eq = (k + 1 < code.size() && code[k + 1] == '=');
            const bool cmp = k > 0 && (code[k - 1] == '!' || code[k - 1] == '<' || code[k - 1] == '>');
            if (!eq && !cmp)
                return true;
            if (eq)
                ++k;
        }
    }
    return false;
}

bool memberIsResetIn(const std::string &code, std::string_view member)
{
    for (size_t at = code.find(member); at != std::string::npos; at = code.find(member, at + 1)) {
        if (at > 0 && isIdentChar(code[at - 1]))
            continue;
        const size_t end = at + member.size();
        if (end < code.size() && isIdentChar(code[end]))
            continue;
        size_t next = end;
        while (next < code.size() && std::isspace(static_cast<unsigned char>(code[next])))
            ++next;
        if (next < code.size()) {
            if (code[next] == '=' && (next + 1 >= code.size() || code[next + 1] != '='))
                return true;
            if (code.compare(next, 7, ".clear(") == 0 || code.compare(next, 7, ".reset(") == 0)
                return true;
            if ((code[next] == '[' || code[next] == '.') && statementHasAssignment(code, next + 1))
                return true;
            if (code[next] == ')') {
                size_t prev = at;
                while (prev > 0 && std::isspace(static_cast<unsigned char>(code[prev - 1])))
                    --prev;
                if (prev > 0 && code[prev - 1] == ':' && (prev < 2 || code[prev - 2] != ':'))
                    return true;
            }
        }
    }
    return false;
}

TEST(GM20BFacadeHotPathSource, RefusedTextureDefersFormattingToColdRefusalPath)
{
    const std::string device = SourceText("../TegraGM20BMetalDevice.mm");
    const std::string refused = Body(device, "static bool refusedTexture(");
    const size_t metalCheck = refused.find("gm20b::shapes::metalRefusal(s)");
    const size_t firstFormat = refused.find("formatShape(shape);");
    ASSERT_NE(metalCheck, std::string::npos);
    ASSERT_NE(firstFormat, std::string::npos);
    EXPECT_LT(metalCheck, firstFormat);
}

TEST(GM20BFacadeHotPathSource, StandInHelpersAndSealAvoidArcRetainRelease)
{
    const std::string standIns = SourceText("../TegraGM20BMetalStandIns.h");
    EXPECT_THAT(standIns, HasSubstr("inline void *gm20bStorageOwnerPtr(__unsafe_unretained SwitchMetalTexture *t)"));
    EXPECT_THAT(standIns, HasSubstr("inline void *gm20bStandInHolderPtr(__unsafe_unretained SwitchMetalTexture *t)"));
    EXPECT_THAT(standIns,
                HasSubstr("std::vector<std::pair<__unsafe_unretained SwitchMetalTexture *, __unsafe_unretained "
                          "SwitchMetalTexture *>> held_;"));

    const std::string seal =
        Body(SourceText("../TegraGM20BMetalRangeSeal.mm"), "void SwitchMetalRangeEncode::finishCommitted(");
    EXPECT_THAT(seal, HasSubstr("__unsafe_unretained SwitchMetalTexture *owner = gm20bStorageOwner(t);"));
    EXPECT_THAT(seal, HasSubstr("for (__unsafe_unretained SwitchMetalTexture *t : fresh_)"));
    EXPECT_THAT(seal, Not(HasSubstr("std::vector<std::pair<void *, SwitchMetalTexture *>>")));
}

TEST(GM20BFacadeHotPathSource, DrawIndexedAndRasterSettersBypassCommandLog)
{
    const std::string enc = SourceText("../TegraGM20BMetalRenderEncoder.mm");
    const std::string drawIdx = Body(enc, "static void recordDrawIndexed(");
    EXPECT_THAT(drawIdx, HasSubstr("if (__builtin_expect(!e->_drawReady || cb->_encFailed || e->_ended, 0))"));
    EXPECT_THAT(drawIdx, HasSubstr("gm20bRecordDrawIndexed("));
    EXPECT_THAT(Body(enc, "- (void)setViewport:(MTLViewport)v"), HasSubstr("_cb->_plan.bindViewport("));
    EXPECT_THAT(Body(enc, "- (void)setCullMode:(MTLCullMode)mode"), HasSubstr("_cb->_plan.bindCull("));
    EXPECT_THAT(Body(enc, "- (void)setFrontFacingWinding:(MTLWinding)w"), HasSubstr("_cb->_plan.bindWinding("));
    EXPECT_THAT(Body(enc, "- (void)setTriangleFillMode:(MTLTriangleFillMode)mode"),
                HasSubstr("_cb->_plan.bindFillMode("));
    EXPECT_THAT(Body(enc, "- (void)setDepthClipMode:(MTLDepthClipMode)mode"), HasSubstr("_cb->_plan.bindDepthClip("));
    EXPECT_THAT(Body(enc, "- (void)setBlendColorRed:(float)r"), HasSubstr("_cb->_plan.bindBlendColor("));
    EXPECT_THAT(Body(enc, "- (void)setStencilReferenceValue:(uint32_t)value"), HasSubstr("_cb->_plan.bindStencilRef("));
    EXPECT_THAT(Body(enc, "- (void)setDepthBias:(float)bias"), HasSubstr("_cb->_plan.bindDepthBias("));
}

TEST(GM20BFacadeHotPathSource, RetainPathsDoNotResetSlotLookupAndSplitPlanGatesOnHasSplit)
{
    const std::string cb = SourceText("../TegraGM20BMetalCommandBuffer.mm");
    EXPECT_THAT(Body(cb, "- (void)retain:(__unsafe_unretained id)object"), Not(HasSubstr("setSlotLookup(")));
    EXPECT_THAT(Body(cb, "void gm20bRetainTextureSlow("), Not(HasSubstr("setSlotLookup(")));

    const std::string splitPlan = SourceText("../TegraGM20BMetalSplitPlan.h");
    EXPECT_THAT(splitPlan, HasSubstr("variants->hasSplit"));
    EXPECT_THAT(splitPlan, HasSubstr("!lastVariants->hasSplit"));
}

TEST(GM20BFacadeHotPathSource, RangeEncodeResetsEveryDataMemberAndCentralizesKernelShadows)
{
    const std::string header = SourceText("../TegraGM20BMetalRangeEncode.h");
    const std::string encode = SourceText("../TegraGM20BMetalEncode.mm");
    const std::string shadows = SourceText("../TegraGM20BMetalKernelShadows.mm");
    const std::string step = SourceText("../TegraGM20BMetalRangeStep.mm");
    const std::string seal = SourceText("../TegraGM20BMetalRangeSeal.mm");

    const std::vector<std::string> members = extractClassDataMembers(header, "class SwitchMetalRangeEncode");
    ASSERT_GE(members.size(), 80u);

    const std::string resetCode = rawBlockBody(stripNoise(encode), "void SwitchMetalRangeEncode::reset()");
    const std::string clearCode =
        rawBlockBody(stripNoise(shadows), "void SwitchMetalRangeEncode::clearKernelShadows()");
    ASSERT_FALSE(resetCode.empty());
    ASSERT_FALSE(clearCode.empty());
    EXPECT_TRUE(Block(encode, "void SwitchMetalRangeEncode::reset()").has("clearKernelShadows();"));

    const std::string combined = resetCode + "\n" + clearCode;
    for (const std::string &member : members) {
        if (member == "ce_")
            continue;
        EXPECT_TRUE(memberIsResetIn(combined, member))
            << "SwitchMetalRangeEncode::" << member << " is not reset in reset() or clearKernelShadows()";
    }

    const CodeText beginShadows = Block(shadows, "void SwitchMetalRangeEncode::beginKernelShadows(");
    EXPECT_TRUE(beginShadows.before("clearKernelShadows();", "hasSurfaceSlots"));
    EXPECT_TRUE(Block(shadows, "void SwitchMetalRangeEncode::endKernelShadows()").has("clearKernelShadows();"));
    EXPECT_TRUE(Block(seal, "bool SwitchMetalRangeEncode::closeEncoders()").has("clearKernelShadows();"));

    const CodeText command = Block(step, "bool SwitchMetalRangeEncode::command(");
    const CodeText dispatch = Block(step, "bool SwitchMetalRangeEncode::encodeDispatch(");
    EXPECT_EQ(command.count("encodeDispatch("), 2u);
    EXPECT_EQ(dispatch.count("beforeKernelDispatch("), 1u);
    EXPECT_EQ(dispatch.count("afterKernelDispatch()"), 1u);
    EXPECT_THAT(step, Not(HasSubstr("!dispatchUses_.empty()")));
}

TEST(GM20BFacadeHotPathSource, BlockNoCopyImportDoesNotRedundantlyCleanInUserland)
{
    const std::string chains = SourceText("../texture_chains.cpp");
    const CodeText over = Block(chains, "bool Device::createBlockTextureOver(");
    EXPECT_FALSE(over.has("cleanToMemory("));
    EXPECT_TRUE(over.has("k_.importPages(bytes, length, i->bo, 0, true)"));
}

}  // namespace
