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
#include <string>

#include <gtest/gtest.h>
#include "kv_namespace_hash.h"

namespace kv {
namespace {

struct NsidCase {
    const char* kvns;
    std::uint32_t nsid;
};

// (kvns, nsid) pairs captured from a deployed libndskv environment. The mapping is part of
// the libndskv contract: a change here means namespaces stop resolving to the data they
// were written with.
constexpr NsidCase kDeployedPairs[] = {
    {"zero-vllm1", 3766547858U},
    {"zero-testtool", 3869419735U},
};

// Regression guards for the draft algorithm (XXH32 with seed 5381), including the empty
// namespace and namespaces with separator characters.
constexpr NsidCase kReferenceValues[] = {
    {"", 2737924617U},
    {"default", 2966421277U},
    {"vllm-ascend", 307057840U},
    {"ns/0", 695474784U},
};

TEST(KvNamespaceHashTest, SeedMatchesLibndskvContract)
{
    EXPECT_EQ(kNamespaceHashSeed, 5381U);
}

TEST(KvNamespaceHashTest, MatchesDeployedEnvironmentPairs)
{
    for (const auto& testCase : kDeployedPairs) {
        SCOPED_TRACE(std::string{"kvns="} + testCase.kvns);
        EXPECT_EQ(KvNamespaceToNsid(testCase.kvns), testCase.nsid);
    }
}

TEST(KvNamespaceHashTest, MatchesReferenceValues)
{
    for (const auto& testCase : kReferenceValues) {
        SCOPED_TRACE(std::string{"kvns="} + testCase.kvns);
        EXPECT_EQ(KvNamespaceToNsid(testCase.kvns), testCase.nsid);
    }
}

TEST(KvNamespaceHashTest, IsStableAcrossRepeatedCalls)
{
    const std::string kvns = "zero-vllm1";
    const auto first = KvNamespaceToNsid(kvns);
    const auto second = KvNamespaceToNsid(std::string{kvns});
    EXPECT_EQ(first, second);
    EXPECT_EQ(first, 3766547858U);
}

}  // namespace
}  // namespace kv
