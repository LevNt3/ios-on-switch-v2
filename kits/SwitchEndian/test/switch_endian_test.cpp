// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <gtest/gtest.h>
#include <cstring>
#include "../SwitchEndian.h"
#include "../SwitchHash.h"
#include "../SwitchHex.h"

namespace {

TEST(SwitchEndian, LittleAndBigEndianRoundTripUnaligned)
{
    uint8_t buf[16] = {};
    switch_put_le16(buf + 1, 0x1234u);
    EXPECT_EQ(buf[1], 0x34u);
    EXPECT_EQ(buf[2], 0x12u);
    EXPECT_EQ(switch_le16(buf + 1), 0x1234u);

    switch_put_be16(buf + 1, 0x1234u);
    EXPECT_EQ(buf[1], 0x12u);
    EXPECT_EQ(buf[2], 0x34u);
    EXPECT_EQ(switch_be16(buf + 1), 0x1234u);

    switch_put_le32(buf + 3, 0x89abcdefu);
    EXPECT_EQ(switch_le32(buf + 3), 0x89abcdefu);
    EXPECT_EQ(switch_volatile_le32(buf + 3), 0x89abcdefu);

    switch_put_be32(buf + 3, 0x89abcdefu);
    EXPECT_EQ(switch_be32(buf + 3), 0x89abcdefu);
    EXPECT_EQ(switch_volatile_be32(buf + 3), 0x89abcdefu);

    switch_put_le64(buf + 5, UINT64_C(0x0123456789abcdef));
    EXPECT_EQ(switch_le64(buf + 5), UINT64_C(0x0123456789abcdef));
    EXPECT_EQ(switch_volatile_le64(buf + 5), UINT64_C(0x0123456789abcdef));

    switch_put_be64(buf + 5, UINT64_C(0x0123456789abcdef));
    EXPECT_EQ(switch_be64(buf + 5), UINT64_C(0x0123456789abcdef));
}

TEST(SwitchHex, NibbleAndDecode)
{
    EXPECT_EQ(switch_hex_nibble('0'), 0);
    EXPECT_EQ(switch_hex_nibble('9'), 9);
    EXPECT_EQ(switch_hex_nibble('a'), 10);
    EXPECT_EQ(switch_hex_nibble('f'), 15);
    EXPECT_EQ(switch_hex_nibble('A'), 10);
    EXPECT_EQ(switch_hex_nibble('F'), 15);
    EXPECT_EQ(switch_hex_nibble('g'), -1);
    EXPECT_EQ(switch_hex_nibble('/'), -1);

    uint8_t out[4] = {};
    ASSERT_TRUE(switch_hex_decode("deADbe05", out, sizeof(out)));
    EXPECT_EQ(out[0], 0xdeu);
    EXPECT_EQ(out[1], 0xadu);
    EXPECT_EQ(out[2], 0xbeu);
    EXPECT_EQ(out[3], 0x05u);
    EXPECT_FALSE(switch_hex_decode("deXZ", out, 2));
}

TEST(SwitchHash, Fnv1aKnownVectors)
{
    EXPECT_EQ(switch_fnv1a_32("", 0), 0x811c9dc5u);
    EXPECT_EQ(switch_fnv1a_32("foobar", 6), 0xbf9cf968u);
    EXPECT_EQ(switch_fnv1a_64("", 0), UINT64_C(0xcbf29ce484222325));
    EXPECT_EQ(switch_fnv1a_64("foobar", 6), UINT64_C(0x85944171f73967e8));

    const uint64_t streamed = switch_fnv1a_64_update(switch_fnv1a_64("foo", 3), "bar", 3);
    EXPECT_EQ(streamed, switch_fnv1a_64("foobar", 6));
}

}  // namespace
