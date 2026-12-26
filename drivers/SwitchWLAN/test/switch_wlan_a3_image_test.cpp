// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <algorithm>
#include <array>
#include <cassert>
#include <vector>
#include "drivers/SwitchWLAN/firmware/a3/image.h"

static void switch_candidate_image()
{
    assert(switch_a3_state_range_valid(0x210b38, 0x180000, 0xc0000));
    assert(switch_a3_state_range_valid(0x240000 - 64, 0x180000, 0xc0000));
    assert(!switch_a3_state_range_valid(0x240000 - 60, 0x180000, 0xc0000));
    assert(!switch_a3_state_range_valid(0x210b39, 0x180000, 0xc0000));
    assert(!switch_a3_state_range_valid(0x17fffc, 0x180000, 0xc0000));
    assert(!switch_a3_state_range_valid(0x210b38, 0x180000, 60));
    assert(!switch_a3_state_range_valid(0xfffffff0, 0xfffffff0, 64));
    std::vector<uint8_t> image(SWITCH_A3_IMAGE_BYTES, 0x7a);
    const std::array<uint32_t, 21> sites = {
        SWITCH_A3_HEAP_CALL,          SWITCH_A3_ATTACH_RETURN,      SWITCH_A3_RX_CALL,
        SWITCH_A3_TX_POINTER,         SWITCH_A3_RSN_BUILD_PTR,      SWITCH_A3_RSN_CALC_PTR,
        SWITCH_A3_RSN_PARSE_PTR,      SWITCH_A3_TX_STATUS_CALL,     SWITCH_A3_PM_STATUS_CALL,
        SWITCH_A3_CHANNEL_CALL,       SWITCH_A3_PM_PREPARE_BRANCH,  SWITCH_A3_PM_SUBMIT_CALL,
        SWITCH_A3_PM_SET_ENTRY,       SWITCH_A3_EARLY_ATTACH_CALL,  SWITCH_A3_AUTH_TX_CALL,
        SWITCH_A3_EAPOL_RX_CALL,      SWITCH_A3_CHANIM_CLOSE_CALL1, SWITCH_A3_CHANIM_CLOSE_CALL2,
        SWITCH_A3_EN0_PKTFETCH_CALL1, SWITCH_A3_EN0_PKTFETCH_CALL2, SWITCH_A3_EN0_RX_CALL,
    };
    const std::array<std::array<uint8_t, 4>, 21> original = {
        {{0xff, 0xf7, 0x96, 0xfd}, {0x20, 0x46, 0x11, 0xb0}, {0xf5, 0xf7, 0x74, 0xf9}, {0xa5, 0xc7, 0x18, 0x00},
         {0x41, 0xe3, 0x19, 0x00}, {0x93, 0xe3, 0x19, 0x00}, {0x89, 0xeb, 0x02, 0x00}, {0xc6, 0xf6, 0x21, 0xfe},
         {0xff, 0xf7, 0x98, 0xfa}, {0xc3, 0xf7, 0x2b, 0xfe}, {0x1b, 0x7a, 0x53, 0xb9}, {0xff, 0xf7, 0x2e, 0xff},
         {0xd0, 0xf8, 0x20, 0x31}, {0xfe, 0xf7, 0x75, 0xfd}, {0x82, 0xf6, 0x70, 0xff}, {0xef, 0xf7, 0xab, 0xfc},
         {0xff, 0xf7, 0xb0, 0xfd}, {0xff, 0xf7, 0x27, 0xfd}, {0xfe, 0xf7, 0x36, 0xfd}, {0xf2, 0xf7, 0xe3, 0xfc},
         {0x3f, 0xf0, 0x76, 0xfc}}};

    struct ZeroPatch {
        uint32_t site;
        std::array<uint8_t, 4> orig;
    };

    const std::array<ZeroPatch, 34> zero_patches = {{
        {0x1e8f44, {0x0c, 0xbf, 0x8c, 0x20}}, {0x18ebc0, {0xfd, 0xf7, 0xfa, 0xf9}},
        {0x193610, {0xf8, 0xf7, 0xd2, 0xfc}}, {0x195f40, {0xf6, 0xf7, 0x3a, 0xf8}},
        {0x196ea8, {0xf5, 0xf7, 0x86, 0xf8}}, {0x196f0e, {0xf5, 0xf7, 0x53, 0xf8}},
        {0x197470, {0xf4, 0xf7, 0xa2, 0xfd}}, {0x199baa, {0xf2, 0xf7, 0x05, 0xfa}},
        {0x199bc0, {0xf2, 0xf7, 0x96, 0xfb}}, {0x199bd0, {0xf2, 0xf7, 0xd7, 0xf9}},
        {0x1a7b4c, {0xe4, 0xf7, 0xbc, 0xfb}}, {0x1a917c, {0xe2, 0xf7, 0x1c, 0xff}},
        {0x1e8e7c, {0x09, 0xf0, 0x5a, 0xfd}}, {0x18ea6e, {0x46, 0xf0, 0xa9, 0xf8}},
        {0x19f07c, {0x35, 0xf0, 0x2c, 0xfe}}, {0x19f12a, {0x35, 0xf0, 0xd5, 0xfd}},
        {0x1a958e, {0x2b, 0xf0, 0x0d, 0xfb}}, {0x1a969c, {0x2b, 0xf0, 0x7e, 0xfa}},
        {0x193cc2, {0x0e, 0xf0, 0x21, 0xfd}}, {0x194426, {0x0e, 0xf0, 0x6f, 0xf9}},
        {0x199720, {0x08, 0xf0, 0xf2, 0xff}}, {0x19a048, {0x08, 0xf0, 0x5e, 0xfb}},
        {0x19a574, {0x08, 0xf0, 0xc8, 0xf8}}, {0x19ade4, {0x08, 0xf0, 0x10, 0xf8}},
        {0x1a6472, {0xfc, 0xf7, 0x49, 0xf9}}, {0x1a6dca, {0xfb, 0xf7, 0x9d, 0xfc}},
        {0x1a71ba, {0xfb, 0xf7, 0xa5, 0xfa}}, {0x1a96ec, {0xf8, 0xf7, 0x1d, 0xff}},
        {0x1a9784, {0xf8, 0xf7, 0xe7, 0xff}}, {0x1a9910, {0xf8, 0xf7, 0xb2, 0xfe}},
        {0x1e8e24, {0x00, 0xf0, 0xbe, 0xff}}, {0x199d4a, {0x03, 0xf0, 0x82, 0xfe}},
        {0x19b0ae, {0x02, 0xf0, 0x66, 0xfd}}, {0x1e8efc, {0x09, 0xf0, 0x38, 0xfb}},
    }};
    const std::array<uint8_t, 4> zero_insn = {0x00, 0x20, 0x00, 0xbf};

    struct FixedPatch {
        uint32_t site;
        std::array<uint8_t, 4> orig;
        std::array<uint8_t, 4> patch;
    };

    const std::array<FixedPatch, 11> fixed_patches = {{
        {0x1e8e86, {0x00, 0xf0, 0xc0, 0x80}, {0x00, 0xbf, 0x00, 0xbf}},
        {0x1d0512, {0x04, 0xf0, 0xd7, 0xbb}, {0x00, 0x20, 0x70, 0x47}},
        {0x1ead7c, {0xa0, 0x68, 0x2a, 0x46}, {0x00, 0xf0, 0x88, 0xb8}},
        {0x1819f8, {0x6a, 0xf1, 0x23, 0xbe}, {0x00, 0x20, 0x70, 0x47}},
        {0x181a00, {0x6a, 0xf1, 0x8c, 0xbc}, {0x00, 0x20, 0x70, 0x47}},
        {0x181d38, {0x69, 0xf1, 0x78, 0xb8}, {0x00, 0x20, 0x70, 0x47}},
        {0x1e8e2e, {0x00, 0xf0, 0xe6, 0x80}, {0x00, 0xbf, 0x00, 0xbf}},
        {0x181938, {0x6f, 0xf1, 0x80, 0xbd}, {0x00, 0x20, 0x70, 0x47}},
        {0x181940, {0x6f, 0xf1, 0x57, 0xbd}, {0x00, 0x20, 0x70, 0x47}},
        {0x181948, {0x6f, 0xf1, 0x6a, 0xbd}, {0xd3, 0xf7, 0x6c, 0xbc}},
        {0x1e8f06, {0x00, 0xf0, 0x90, 0x80}, {0x00, 0xbf, 0x00, 0xbf}},
    }};
    for (size_t index = 0; index < sites.size(); ++index)
        std::copy(original[index].begin(), original[index].end(), image.begin() + sites[index] - SWITCH_A3_IMAGE_BASE);
    for (const auto &zp : zero_patches)
        std::copy(zp.orig.begin(), zp.orig.end(), image.begin() + zp.site - SWITCH_A3_IMAGE_BASE);
    for (const auto &fp : fixed_patches)
        std::copy(fp.orig.begin(), fp.orig.end(), image.begin() + fp.site - SWITCH_A3_IMAGE_BASE);
    std::vector<uint8_t> payload(SWITCH_A3_CANDIDATE_MAX_BYTES);
    std::vector<uint8_t> out(SWITCH_A3_PAYLOAD_BASE - SWITCH_A3_IMAGE_BASE + payload.size(), 0xa5);
    const switch_a3_candidate_entries entries = {0x20e7dc, 0x20e810, 0x20e840, 0x20e870, 0x20e8a0, 0x20e8d0, 0x20e900,
                                                 0x20e930, 0x20e960, 0x20e990, 0x20e9c0, 0x20e9f0, 0x20ea20, 0x20ea50,
                                                 0x20ea80, 0x20eab0, 0x20eae0, 0x20eb10, 0x20eb40};
    assert(switch_a3_patch_candidate_image(image.data(), image.size(), out.data(), out.size(), payload.data(),
                                           payload.size(), &entries));
    const auto *pointer = out.data() + SWITCH_A3_TX_POINTER - SWITCH_A3_IMAGE_BASE;
    assert(pointer[0] == 0x71 && pointer[1] == 0xe8 && pointer[2] == 0x20 && pointer[3] == 0);
    const auto *rsn_build = out.data() + SWITCH_A3_RSN_BUILD_PTR - SWITCH_A3_IMAGE_BASE;
    assert(rsn_build[0] == 0x51 && rsn_build[1] == 0xea && rsn_build[2] == 0x20 && rsn_build[3] == 0);
    const auto *rsn_calc = out.data() + SWITCH_A3_RSN_CALC_PTR - SWITCH_A3_IMAGE_BASE;
    assert(rsn_calc[0] == 0x81 && rsn_calc[1] == 0xea && rsn_calc[2] == 0x20 && rsn_calc[3] == 0);
    const auto *rsn_parse = out.data() + SWITCH_A3_RSN_PARSE_PTR - SWITCH_A3_IMAGE_BASE;
    assert(rsn_parse[0] == 0xb1 && rsn_parse[1] == 0xea && rsn_parse[2] == 0x20 && rsn_parse[3] == 0);
    for (const auto &zp : zero_patches)
        assert(!memcmp(out.data() + zp.site - SWITCH_A3_IMAGE_BASE, zero_insn.data(), zero_insn.size()));
    for (const auto &fp : fixed_patches)
        assert(!memcmp(out.data() + fp.site - SWITCH_A3_IMAGE_BASE, fp.patch.data(), fp.patch.size()));
    assert(out[0x1a2de6 - SWITCH_A3_IMAGE_BASE] == 0x7a);
    assert(std::equal(payload.begin(), payload.end(), out.end() - payload.size()));
    assert(!switch_a3_patch_image(image.data(), image.size(), out.data(), out.size(), payload.data(), payload.size(),
                                  entries.heap, entries.attach, entries.rx));
    for (const auto size : {size_t(0), payload.size() - 1, payload.size() + 4})
        assert(!switch_a3_patch_candidate_image(image.data(), image.size(), out.data(), out.size(), payload.data(),
                                                size, &entries));
    const auto unchanged = out;
    for (const auto site : sites) {
        image[site - SWITCH_A3_IMAGE_BASE] ^= 1;
        assert(!switch_a3_patch_candidate_image(image.data(), image.size(), out.data(), out.size(), payload.data(),
                                                payload.size(), &entries));
        assert(out == unchanged);
        image[site - SWITCH_A3_IMAGE_BASE] ^= 1;
    }
    for (const auto &zp : zero_patches) {
        image[zp.site - SWITCH_A3_IMAGE_BASE] ^= 1;
        assert(!switch_a3_patch_candidate_image(image.data(), image.size(), out.data(), out.size(), payload.data(),
                                                payload.size(), &entries));
        assert(out == unchanged);
        image[zp.site - SWITCH_A3_IMAGE_BASE] ^= 1;
    }
    for (const auto &fp : fixed_patches) {
        image[fp.site - SWITCH_A3_IMAGE_BASE] ^= 1;
        assert(!switch_a3_patch_candidate_image(image.data(), image.size(), out.data(), out.size(), payload.data(),
                                                payload.size(), &entries));
        assert(out == unchanged);
        image[fp.site - SWITCH_A3_IMAGE_BASE] ^= 1;
    }
    for (const auto entry :
         {&switch_a3_candidate_entries::heap, &switch_a3_candidate_entries::attach, &switch_a3_candidate_entries::rx,
          &switch_a3_candidate_entries::tx, &switch_a3_candidate_entries::tx_status,
          &switch_a3_candidate_entries::pm_status, &switch_a3_candidate_entries::channel,
          &switch_a3_candidate_entries::pm_prepare, &switch_a3_candidate_entries::pm_submit,
          &switch_a3_candidate_entries::pm_set, &switch_a3_candidate_entries::early_attach,
          &switch_a3_candidate_entries::auth_tx, &switch_a3_candidate_entries::eapol_rx,
          &switch_a3_candidate_entries::rsn_build, &switch_a3_candidate_entries::rsn_calc,
          &switch_a3_candidate_entries::rsn_parse, &switch_a3_candidate_entries::chanim_close,
          &switch_a3_candidate_entries::en0_pktfetch, &switch_a3_candidate_entries::en0_rx})
        for (const auto value : {SWITCH_A3_PAYLOAD_BASE - 2u, SWITCH_A3_PAYLOAD_BASE + 1u,
                                 SWITCH_A3_PAYLOAD_BASE + static_cast<uint32_t>(payload.size())}) {
            auto invalid = entries;
            invalid.*entry = value;
            assert(!switch_a3_patch_candidate_image(image.data(), image.size(), out.data(), out.size(), payload.data(),
                                                    payload.size(), &invalid));
            assert(out == unchanged);
        }
}

int main()
{
    std::vector<uint8_t> image(SWITCH_A3_IMAGE_BYTES, 0x7a);
    const std::array<uint8_t, 4> heap = {0xff, 0xf7, 0x96, 0xfd};
    const std::array<uint8_t, 4> rx = {0xf5, 0xf7, 0x74, 0xf9};
    const std::array<uint8_t, 4> attach = {0x20, 0x46, 0x11, 0xb0};
    std::copy(heap.begin(), heap.end(), image.begin() + SWITCH_A3_HEAP_CALL - SWITCH_A3_IMAGE_BASE);
    std::copy(attach.begin(), attach.end(), image.begin() + SWITCH_A3_ATTACH_RETURN - SWITCH_A3_IMAGE_BASE);
    std::copy(rx.begin(), rx.end(), image.begin() + SWITCH_A3_RX_CALL - SWITCH_A3_IMAGE_BASE);
    std::array<uint8_t, 404> payload{};
    std::vector<uint8_t> out(SWITCH_A3_PAYLOAD_BASE - SWITCH_A3_IMAGE_BASE + payload.size(), 0xa5);
    assert(switch_a3_patch_image(image.data(), image.size(), out.data(), out.size(), payload.data(), payload.size(),
                                 0x20e7dc, 0x20e80c, 0x20e820));
    const std::array<uint8_t, 4> heap_branch = {0x2e, 0xf0, 0xb6, 0xfb};
    const std::array<uint8_t, 4> attach_branch = {0x24, 0xf0, 0x3d, 0xbe};
    assert(!memcmp(out.data() + SWITCH_A3_HEAP_CALL - SWITCH_A3_IMAGE_BASE, heap_branch.data(), 4));
    assert(!memcmp(out.data() + SWITCH_A3_ATTACH_RETURN - SWITCH_A3_IMAGE_BASE, attach_branch.data(), 4));
    assert(out.front() == image.front());
    assert(out[image.size()] == 0 && out[image.size() + 2] == 0);
    assert(std::equal(payload.begin(), payload.end(), out.end() - payload.size()));
    const auto unchanged = out;
    image[SWITCH_A3_HEAP_CALL - SWITCH_A3_IMAGE_BASE] ^= 1;
    assert(!switch_a3_patch_image(image.data(), image.size(), out.data(), out.size(), payload.data(), payload.size(),
                                  0x20e7dc, 0x20e80c, 0x20e820));
    assert(out == unchanged);
    image[SWITCH_A3_HEAP_CALL - SWITCH_A3_IMAGE_BASE] ^= 1;
    for (const auto size : {size_t(0), payload.size() - 1, size_t(SWITCH_A3_MAX_PAYLOAD_BYTES + 4)})
        assert(!switch_a3_patch_image(image.data(), image.size(), out.data(), out.size(), payload.data(), size,
                                      0x20e7dc, 0x20e80c, 0x20e820));
    assert(!switch_a3_patch_image(image.data(), image.size(), out.data(), out.size() - 1, payload.data(),
                                  payload.size(), 0x20e7dc, 0x20e80c, 0x20e820));
    assert(!switch_a3_patch_image(image.data(), image.size(), out.data(), out.size(), payload.data(), payload.size(),
                                  0x20e7dd, 0x20e80c, 0x20e820));
    assert(!switch_a3_patch_image(image.data(), image.size(), out.data(), out.size(), payload.data(), payload.size(),
                                  0x20e7dc, SWITCH_A3_PAYLOAD_BASE + payload.size(), 0x20e820));
    assert(!switch_a3_patch_image(image.data(), image.size(), out.data(), out.size(), payload.data(), payload.size(),
                                  0x20e7dc, 0x20e80c, 0x20e821));
    for (const auto site : {SWITCH_A3_RX_CALL, SWITCH_A3_ATTACH_RETURN}) {
        image[site - SWITCH_A3_IMAGE_BASE] ^= 1;
        assert(!switch_a3_patch_image(image.data(), image.size(), out.data(), out.size(), payload.data(),
                                      payload.size(), 0x20e7dc, 0x20e80c, 0x20e820));
        assert(out == unchanged);
        image[site - SWITCH_A3_IMAGE_BASE] ^= 1;
    }
    assert(out == unchanged);
    switch_candidate_image();
}
