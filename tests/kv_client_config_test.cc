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
#include <cstdio>
#include <fstream>
#include <string>

#include <gtest/gtest.h>
#include "kv_types.h"

namespace kv {
namespace {

// The configuration consumed by NDSKvClient::Init (see draft.md).
constexpr const char* kDraftConfigContent =
    "view.config_path=/path/to/nds_config.conf\n"
    "client.contiguous_block_affinity.block_count=1\n";

class KvClientConfigTest : public ::testing::Test {
protected:
    void SetUp() override
    {
        configPath_ = ::testing::TempDir() + "kv_client_config_test.conf";
    }

    void TearDown() override { std::remove(configPath_.c_str()); }

    bool WriteConfig(const std::string& content) const
    {
        std::ofstream configFile{configPath_};
        if (!configFile.is_open()) { return false; }
        configFile << content;
        return configFile.good();
    }

    std::string configPath_;
};

TEST_F(KvClientConfigTest, LoadsDraftConfigIntoAttrs)
{
    ASSERT_TRUE(WriteConfig(kDraftConfigContent));

    KvClientConfig config;
    const auto status = KvClientConfig::LoadFromFile(configPath_, config);

    ASSERT_TRUE(status.ok()) << status.message;
    ASSERT_EQ(config.attrs.count("view.config_path"), std::size_t{1});
    EXPECT_EQ(config.attrs.at("view.config_path"), "/path/to/nds_config.conf");
    // "client." prefix is stripped when the entry is stored in attrs.
    ASSERT_EQ(config.attrs.count("contiguous_block_affinity.block_count"), std::size_t{1});
    EXPECT_EQ(config.attrs.at("contiguous_block_affinity.block_count"), "1");
    EXPECT_EQ(config.attrs.count("client.contiguous_block_affinity.block_count"), std::size_t{0});
    EXPECT_EQ(config.attrs.size(), std::size_t{2});
}

TEST_F(KvClientConfigTest, NormalizesHashTableAliasesIntoAttrs)
{
    // Camel case and snake case aliases must land on the same attrs keys; comments, blank
    // lines and surrounding whitespace are ignored.
    ASSERT_TRUE(WriteConfig("# router settings\n"
                            "\n"
                            "  client.hashTable.type = CONTIGUOUS_BLOCK_AFFINITY  \n"
                            "client.ring_hash.virtual_node_count=128\n"
                            "client.hashTable.maglev.tableSize=8191\n"
                            "client.hashTable.contiguousBlockAffinity.fullSpreadType=even\n"
                            "client.contiguous_block_affinity.dynamic_adjust_enabled=1\n"
                            "client.hashTable.batchTopKAffinity.topK=8\n"));

    KvClientConfig config;
    const auto status = KvClientConfig::LoadFromFile(configPath_, config);

    ASSERT_TRUE(status.ok()) << status.message;
    EXPECT_EQ(config.attrs.at("hash_table.type"), "CONTIGUOUS_BLOCK_AFFINITY");
    EXPECT_EQ(config.attrs.at("ring_hash.virtual_node_count"), "128");
    EXPECT_EQ(config.attrs.at("maglev.table_size"), "8191");
    EXPECT_EQ(config.attrs.at("contiguous_block_affinity.full_spread_type"), "even");
    EXPECT_EQ(config.attrs.at("contiguous_block_affinity.dynamic_adjust_enabled"), "1");
    EXPECT_EQ(config.attrs.at("batch_topk_affinity.top_k"), "8");
    EXPECT_EQ(config.attrs.size(), std::size_t{6});
}

TEST_F(KvClientConfigTest, LoadsWorkerThreadNumIntoAttrs)
{
    // NDSKvClient reads the worker count from attrs, so the "client." prefix is stripped.
    ASSERT_TRUE(WriteConfig("client.worker_thread_num=8\n"));
    KvClientConfig config;
    ASSERT_TRUE(KvClientConfig::LoadFromFile(configPath_, config).ok());
    EXPECT_EQ(config.attrs.at("worker_thread_num"), "8");

    // The camel case alias lands on the same key.
    ASSERT_TRUE(WriteConfig("view.config_path=/tmp/nds.conf\nclient.workerThreadNum=2\n"));
    ASSERT_TRUE(KvClientConfig::LoadFromFile(configPath_, config).ok());
    EXPECT_EQ(config.attrs.at("worker_thread_num"), "2");
}

TEST_F(KvClientConfigTest, LoadFromFileReplacesPreviousContent)
{
    ASSERT_TRUE(WriteConfig(kDraftConfigContent));

    KvClientConfig config;
    config.clientId = "stale-client";
    config.attrs["stale.key"] = "1";

    const auto status = KvClientConfig::LoadFromFile(configPath_, config);

    ASSERT_TRUE(status.ok()) << status.message;
    EXPECT_TRUE(config.clientId.empty());
    EXPECT_EQ(config.attrs.count("stale.key"), std::size_t{0});
    EXPECT_EQ(config.attrs.size(), std::size_t{2});
}

TEST_F(KvClientConfigTest, MissingFileReturnsNotFound)
{
    // Never created: the fixture only writes the config file when a test asks for it.
    KvClientConfig config;
    const auto status = KvClientConfig::LoadFromFile(configPath_, config);

    EXPECT_EQ(status.code, StatusCode::NOT_FOUND);
    EXPECT_FALSE(status.message.empty());
    EXPECT_TRUE(config.attrs.empty());
}

}  // namespace
}  // namespace kv
