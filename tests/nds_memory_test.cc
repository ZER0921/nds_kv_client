/**
 * MIT License
 *
 * Copyright (c) Huawei Technologies Co., Ltd. 2026. All rights reserved.
 *
 * Permission is hereby granted, free of charge, to any person obtaining a copy
 * of this software and associated documentation files (the "Software"), to deal
 * in the Software without restriction, including without limitation the rights
 * to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
 * copies of the Software, and to permit persons to whom the Software is
 * furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in all
 * copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
 * AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 * OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
 * SOFTWARE.
 */
#include <cstdint>
#include <cstdio>
#include <fstream>
#include <string>
#include <algorithm>
#include <vector>

#include <gtest/gtest.h>
#include "nds_interface.h"
#include "nds_memory.h"

namespace {

constexpr std::size_t kValueSize = 4096;
constexpr std::size_t kSlotCount = 8;
constexpr std::uint32_t kNsid = 0;

// One registered pool with a few slots, like the caller-managed memory of a real client:
// every source/destination buffer handed to NDS::* must live inside it.
class NdsMemoryTest : public ::testing::Test {
protected:
    void SetUp() override
    {
        NDS::memory::Reset();
        region_.assign(kValueSize * kSlotCount, 0);
        ASSERT_EQ(NDS::init(region_.data(), region_.size(), nullptr), 0);
    }

    void TearDown() override { NDS::memory::Reset(); }

    static std::vector<std::uint8_t> Bytes(std::initializer_list<std::uint8_t> values)
    {
        return std::vector<std::uint8_t>{values};
    }

    static std::vector<std::uint8_t> MakeValue(std::uint8_t seed, std::size_t size)
    {
        std::vector<std::uint8_t> value(size);
        for (std::size_t i = 0; i < size; ++i) {
            value[i] = static_cast<std::uint8_t>(seed + i);
        }
        return value;
    }

    // Pointer into the registered pool at slot `index`.
    std::uint8_t* Slot(std::size_t index)
    {
        EXPECT_LT(index, kSlotCount);
        return region_.data() + index * kValueSize;
    }

    // Copies `bytes` into slot `index` and returns the (registered) pointer.
    std::uint8_t* Stage(std::size_t index, const std::vector<std::uint8_t>& bytes)
    {
        EXPECT_LE(bytes.size(), kValueSize);
        std::uint8_t* destination = Slot(index);
        std::copy(bytes.begin(), bytes.end(), destination);
        return destination;
    }

    std::vector<std::uint8_t> ReadSlot(std::size_t index, std::size_t length)
    {
        const std::uint8_t* source = Slot(index);
        return std::vector<std::uint8_t>(source, source + length);
    }

    std::vector<std::uint8_t> region_;
};

TEST_F(NdsMemoryTest, PutThenGetRoundTrips)
{
    const auto payload = MakeValue(1, 16);
    ASSERT_EQ(NDS::put(1, 0, Stage(0, payload), 0, payload.size(), kNsid), 0);
    ASSERT_EQ(NDS::get(1, 0, Slot(1), 0, payload.size(), kNsid), 0);
    EXPECT_EQ(ReadSlot(1, payload.size()), payload);
}

TEST_F(NdsMemoryTest, GetHonoursOffset)
{
    const auto payload = MakeValue(10, 32);
    ASSERT_EQ(NDS::put(2, 0, Stage(0, payload), 0, payload.size(), kNsid), 0);

    ASSERT_EQ(NDS::get(2, 0, Slot(1), 8, 8, kNsid), 0);
    EXPECT_EQ(ReadSlot(1, 8), std::vector<std::uint8_t>(payload.begin() + 8, payload.begin() + 16));
}

TEST_F(NdsMemoryTest, MissingBlockFailsRead)
{
    EXPECT_EQ(NDS::get(42, 0, Slot(0), 0, 8, kNsid), -1);
}

TEST_F(NdsMemoryTest, ShortWriteReadsAsZeroFilledTail)
{
    const auto payload = MakeValue(3, 8);
    ASSERT_EQ(NDS::put(3, 0, Stage(0, payload), 0, payload.size(), kNsid), 0);

    std::fill(Slot(1), Slot(1) + 16, 0xAA);
    ASSERT_EQ(NDS::get(3, 0, Slot(1), 0, 16, kNsid), 0);
    EXPECT_EQ(ReadSlot(1, 8), payload);
    EXPECT_EQ(ReadSlot(1, 16).size(), std::size_t{16});
    EXPECT_EQ(std::vector<std::uint8_t>(Slot(1) + 8, Slot(1) + 16), std::vector<std::uint8_t>(8, 0));
}

TEST_F(NdsMemoryTest, RejectsBuffersOutsideRegisteredMemory)
{
    std::vector<std::uint8_t> outside(kValueSize, 0);
    EXPECT_EQ(NDS::get(1, 0, outside.data(), 0, 8, kNsid), -1);
    EXPECT_EQ(NDS::put(1, 0, outside.data(), 0, 8, kNsid), -1);
}

TEST_F(NdsMemoryTest, RejectsRangesBeyondValueSize)
{
    // The default slot size comes from the wrapper defaults (32 MiB), independent of how much
    // memory a caller registers.
    const auto valueSize = NDS::memory::ValueSize(kNsid);
    ASSERT_GT(valueSize, kValueSize);
    EXPECT_EQ(NDS::put(4, 0, Slot(0), valueSize - 8, 16, kNsid), -1);

    const auto payload = MakeValue(4, 16);
    ASSERT_EQ(NDS::put(4, 0, Stage(0, payload), 0, payload.size(), kNsid), 0);
    EXPECT_EQ(NDS::get(4, 0, Slot(1), valueSize - 8, 16, kNsid), -1);
}

TEST_F(NdsMemoryTest, IsExistsReportsLeadingHitCount)
{
    const auto payload = MakeValue(7, 16);
    // Blocks 1, 2 and 4 exist; 3 does not.
    for (std::uint64_t block : {1ULL, 2ULL, 4ULL}) {
        ASSERT_EQ(NDS::put(block, 0, Stage(0, payload), 0, payload.size(), kNsid), 0);
    }

    EXPECT_EQ(NDS::isExists({1, 2, 3, 4}, {0, 0, 0, 0}, kNsid), 2);
    EXPECT_EQ(NDS::isExists({1, 2}, {0, 0}, kNsid), 2);
    EXPECT_EQ(NDS::isExists({3, 4}, {0, 0}, kNsid), 0);
    EXPECT_EQ(NDS::isExists({}, {}, kNsid), 0);
    EXPECT_EQ(NDS::isExists({1, 2}, {0}, kNsid), -1);
}

TEST_F(NdsMemoryTest, IsolatesNamespaces)
{
    const auto payload = MakeValue(5, 16);
    ASSERT_EQ(NDS::put(9, 0, Stage(0, payload), 0, payload.size(), kNsid), 0);

    EXPECT_EQ(NDS::isExists({9}, {0}, 1), 0);
    EXPECT_EQ(NDS::isExists({9}, {0}, kNsid), 1);
    EXPECT_EQ(NDS::get(9, 0, Slot(1), 0, payload.size(), 1), -1);
    ASSERT_EQ(NDS::get(9, 0, Slot(1), 0, payload.size(), kNsid), 0);
    EXPECT_EQ(ReadSlot(1, payload.size()), payload);
}

TEST_F(NdsMemoryTest, KeepsKeyHighAndKeyLowApart)
{
    const auto payload = MakeValue(9, 8);
    ASSERT_EQ(NDS::put(1, 1, Stage(0, payload), 0, payload.size(), kNsid), 0);

    EXPECT_EQ(NDS::get(1, 0, Slot(1), 0, payload.size(), kNsid), -1);
    ASSERT_EQ(NDS::get(1, 1, Slot(1), 0, payload.size(), kNsid), 0);
    EXPECT_EQ(ReadSlot(1, payload.size()), payload);
}

TEST_F(NdsMemoryTest, BatchPutThenBatchGetPreservesData)
{
    const auto first = MakeValue(1, 16);
    const auto second = MakeValue(2, 24);
    const auto third = MakeValue(3, 32);

    ASSERT_EQ(NDS::batchPut({10, 11, 12}, {0, 0, 0},
                            {Stage(0, first), Stage(1, second), Stage(2, third)}, {0, 0, 0},
                            {first.size(), second.size(), third.size()}, {kNsid, kNsid, kNsid}),
              0);

    ASSERT_EQ(NDS::batchGet({10, 11, 12}, {0, 0, 0}, {Slot(0), Slot(1), Slot(2)}, {0, 0, 0},
                            {first.size(), second.size(), third.size()}, {kNsid, kNsid, kNsid}),
              0);

    EXPECT_EQ(ReadSlot(0, first.size()), first);
    EXPECT_EQ(ReadSlot(1, second.size()), second);
    EXPECT_EQ(ReadSlot(2, third.size()), third);
}

TEST_F(NdsMemoryTest, BatchGetReportsMissingBlocks)
{
    const auto payload = MakeValue(4, 16);
    ASSERT_EQ(NDS::batchPut({20, 21}, {0, 0}, {Stage(0, payload), Stage(1, payload)}, {0, 0},
                            {payload.size(), payload.size()}, {kNsid, kNsid}),
              0);

    EXPECT_EQ(NDS::batchGet({20, 22}, {0, 0}, {Slot(0), Slot(1)}, {0, 0},
                            {payload.size(), payload.size()}, {kNsid, kNsid}),
              1);
}

TEST_F(NdsMemoryTest, BatchRejectsDuplicateBlocks)
{
    const auto payload = MakeValue(6, 16);
    EXPECT_EQ(NDS::batchPut({30, 30}, {0, 0}, {Slot(0), Slot(1)}, {0, 0},
                            {payload.size(), payload.size()}, {kNsid, kNsid}),
              -1);
    EXPECT_EQ(NDS::batchGet({30, 30}, {0, 0}, {Slot(0), Slot(1)}, {0, 0},
                            {payload.size(), payload.size()}, {kNsid, kNsid}),
              -1);
}

TEST_F(NdsMemoryTest, BatchRejectsMismatchedVectorSizes)
{
    const auto payload = MakeValue(8, 16);
    EXPECT_EQ(NDS::batchPut({40, 41}, {0}, {Slot(0), Slot(1)}, {0, 0},
                            {payload.size(), payload.size()}, {kNsid, kNsid}),
              -1);
}

TEST_F(NdsMemoryTest, SegsRoundTripMultiSegmentBlock)
{
    // One block, three segments of 1, 2 and 3 bytes laid out from slot offset 0.
    const auto segA = Bytes({0xA1});
    const auto segB = Bytes({0xB1, 0xB2});
    const auto segC = Bytes({0xC1, 0xC2, 0xC3});

    ASSERT_EQ(NDS::batchPutSegs({50}, {0}, {3},
                                {Stage(0, segA), Stage(1, segB), Stage(2, segC)},
                                {segA.size(), segB.size(), segC.size()}, {kNsid}),
              0);

    ASSERT_EQ(NDS::batchGetSegs({50}, {0}, {3}, {Slot(0), Slot(1), Slot(2)},
                                {segA.size(), segB.size(), segC.size()}, {kNsid}),
              0);

    EXPECT_EQ(ReadSlot(0, segA.size()), segA);
    EXPECT_EQ(ReadSlot(1, segB.size()), segB);
    EXPECT_EQ(ReadSlot(2, segC.size()), segC);

    // The segments form a single slot: a flat read sees them back to back.
    ASSERT_EQ(NDS::get(50, 0, Slot(3), 0, 6, kNsid), 0);
    EXPECT_EQ(ReadSlot(3, 6), Bytes({0xA1, 0xB1, 0xB2, 0xC1, 0xC2, 0xC3}));
}

TEST_F(NdsMemoryTest, SegsRejectInconsistentArguments)
{
    EXPECT_EQ(NDS::batchPutSegs({60}, {0}, {2}, {Slot(0)}, {4}, {kNsid}), -1);
    EXPECT_EQ(NDS::batchPutSegs({60}, {0}, {0}, {Slot(0)}, {4}, {kNsid}), -1);
    EXPECT_EQ(NDS::batchPutSegs({60, 60}, {0, 0}, {1, 1}, {Slot(0), Slot(1)}, {4, 4},
                                {kNsid, kNsid}),
              -1);
}

TEST_F(NdsMemoryTest, SegsReportMissingBlock)
{
    EXPECT_EQ(NDS::batchGetSegs({70}, {0}, {1}, {Slot(0)}, {4}, {kNsid}), 1);
}

TEST_F(NdsMemoryTest, LoadsValueSizeFromWrapperConfig)
{
    const std::string configPath = ::testing::TempDir() + "nds_memory_wrapper_config.conf";
    const std::string wrapperPath = ::testing::TempDir() + "nds_wrapper.conf";
    {
        std::ofstream wrapperFile{wrapperPath};
        ASSERT_TRUE(wrapperFile.is_open());
        wrapperFile << "# in-memory backend settings\n"
                    << "value_size_kb=16\n"
                    << "value_size_kb_nsid7=4\n";
    }

    ASSERT_EQ(NDS::init(region_.data(), region_.size(), configPath.c_str()), 0);
    EXPECT_EQ(NDS::memory::ValueSize(kNsid), 16U * 1024U);
    EXPECT_EQ(NDS::memory::ValueSize(7), 4U * 1024U);

    // The per-namespace override is enforced on the smaller nsid only.
    EXPECT_EQ(NDS::put(1, 0, Slot(0), 4U * 1024U - 4, 8, 7), -1);
    EXPECT_EQ(NDS::put(1, 0, Slot(0), 4U * 1024U - 4, 8, 8), 0);

    std::remove(configPath.c_str());
    std::remove(wrapperPath.c_str());
}

TEST_F(NdsMemoryTest, ResetClearsStoredBlocks)
{
    const auto payload = MakeValue(11, 8);
    ASSERT_EQ(NDS::put(80, 0, Stage(0, payload), 0, payload.size(), kNsid), 0);
    EXPECT_EQ(NDS::memory::BlockCount(), 1U);

    NDS::memory::Reset();
    EXPECT_EQ(NDS::memory::BlockCount(), 0U);
    EXPECT_EQ(NDS::memory::ValueSize(kNsid), 32U * 1024U * 1024U);
}

}  // namespace
