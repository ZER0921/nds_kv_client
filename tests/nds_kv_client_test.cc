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
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <future>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

#include "kv_client.h"
#include "kv_namespace_hash.h"
#include "kv_types.h"
#include "nds_interface.h"
#include "nds_kv_client.h"
#include "nds_memory.h"

namespace {

// value_size configured through nds_wrapper.conf, see SetUp().
constexpr std::size_t kValueSize = 4096;
constexpr std::size_t kSlotCount = 16;
constexpr std::string_view kKvns = "test-ns";
constexpr std::uint64_t kWaitTimeoutMs = 5000;
constexpr std::string_view kConfigPathAttr = "view.config_path";
constexpr std::string_view kBlockCountAttr = "contiguous_block_affinity.block_count";
// Mirrors NDSKvClient's defaults (see src/nds_kv_client.cc).
constexpr std::size_t kDefaultWorkerCount = 4;
constexpr std::size_t kMaxWorkerCount = 16;

// Little-endian BinaryKey, matching NDSKvClient's block id mapping.
kv::BinaryKey MakeBinaryKey(std::uint64_t id)
{
    kv::BinaryKey key{};
    for (std::size_t i = 0; i < kv::kCacheKeySizeBytes; ++i) {
        key[i] = static_cast<std::byte>((id >> (8 * i)) & 0xFFU);
    }
    return key;
}

kv::CacheKey Key(std::uint64_t id)
{
    return kv::CacheKey::FromBytes(MakeBinaryKey(id));
}

// Number of threads of this process; 0 when /proc is unavailable.
std::size_t ThreadCount()
{
    std::error_code error;
    std::size_t count = 0;
    for (auto it = std::filesystem::directory_iterator{"/proc/self/task", error};
         !error && it != std::filesystem::directory_iterator{}; it.increment(error)) {
        ++count;
    }
    return count;
}

class NdsKvClientTest : public ::testing::Test {
protected:
    void SetUp() override
    {
        NDS::memory::Reset();

        static std::atomic<int> counter{0};
        const auto* testInfo = ::testing::UnitTest::GetInstance()->current_test_info();
        dir_ = std::filesystem::temp_directory_path() /
               ("nds_kv_client_" + std::string{testInfo->name()} + "_" +
                std::to_string(counter.fetch_add(1)));
        std::filesystem::remove_all(dir_);
        std::filesystem::create_directories(dir_);

        ndsConfigPath_ = (dir_ / "nds_config.conf").string();
        WriteFile(dir_ / "nds_wrapper.conf", "value_size=" + std::to_string(kValueSize) + "\n");
        pool_.assign(kValueSize * kSlotCount, 0);
    }

    void TearDown() override
    {
        client_.reset();
        NDS::memory::Reset();
        std::error_code error;
        std::filesystem::remove_all(dir_, error);
    }

    static void WriteFile(const std::filesystem::path& path, const std::string& content)
    {
        std::ofstream stream{path};
        ASSERT_TRUE(stream.is_open());
        stream << content;
    }

    std::string WriteClientConfig(std::size_t blockCount, const std::string& extraLines = "")
    {
        const auto path = dir_ / "client.conf";
        WriteFile(path, std::string{kConfigPathAttr} + "=" + ndsConfigPath_ + "\n" +
                            "client." + std::string{kBlockCountAttr} + "=" +
                            std::to_string(blockCount) + "\n" + extraLines);
        return path.string();
    }

    // `workerThreads` empty means "do not set worker_thread_num", i.e. use the client default.
    kv::KvClientConfig MakeConfig(std::size_t blockCount, std::uint64_t defaultWaitMs = 100,
                                 const std::string& workerThreads = "")
    {
        kv::KvClientConfig config;
        config.attrs[std::string{kConfigPathAttr}] = ndsConfigPath_;
        config.attrs[std::string{kBlockCountAttr}] = std::to_string(blockCount);
        config.defaultWaitTimeoutMs = defaultWaitMs;
        if (!workerThreads.empty()) { config.attrs["worker_thread_num"] = workerThreads; }
        return config;
    }

    void CreateClient()
    {
        client_ = kv::CreateKvClient();
        ASSERT_NE(client_, nullptr);
    }

    void InitClient(std::size_t blockCount, std::uint64_t defaultWaitMs = 100,
                     const std::string& workerThreads = "")
    {
        CreateClient();
        const kv::Status status =
            client_->Init(MakeConfig(blockCount, defaultWaitMs, workerThreads));
        ASSERT_EQ(status.code, kv::StatusCode::OK) << status.message;
    }

    // Splits the pool into `count` contiguous regions.
    std::vector<kv::MemoryRegion> PoolRegions(std::size_t count)
    {
        std::vector<kv::MemoryRegion> regions;
        const std::size_t total = pool_.size();
        for (std::size_t i = 0; i < count; ++i) {
            const std::size_t begin = total * i / count;
            const std::size_t end = total * (i + 1) / count;
            kv::MemoryRegion region;
            region.memoryType = kv::MemoryType::HOST;
            region.addr = reinterpret_cast<std::uint64_t>(pool_.data() + begin);
            region.size = end - begin;
            regions.push_back(region);
        }
        return regions;
    }

    // Init + RegisterRegions for the whole pool split into `blockCount` regions.
    void RegisterPool(std::size_t blockCount = 1, const std::string& workerThreads = "")
    {
        InitClient(blockCount, 100, workerThreads);
        const kv::Status status = client_->RegisterRegions(PoolRegions(blockCount), registered_);
        ASSERT_EQ(status.code, kv::StatusCode::OK) << status.message;
        ASSERT_EQ(registered_.size(), blockCount);
    }

    std::uint8_t* Slot(std::size_t index)
    {
        EXPECT_LT(index, kSlotCount);
        return pool_.data() + index * kValueSize;
    }

    // Fills slot `index` with `size` bytes derived from `seed` and returns its address.
    std::uint8_t* Stage(std::size_t index, std::size_t size, std::uint8_t seed)
    {
        EXPECT_LE(size, kValueSize);
        std::uint8_t* destination = Slot(index);
        for (std::size_t i = 0; i < size; ++i) {
            destination[i] = static_cast<std::uint8_t>(seed + i);
        }
        return destination;
    }

    std::vector<std::uint8_t> Bytes(std::size_t index, std::size_t size)
    {
        return std::vector<std::uint8_t>{Slot(index), Slot(index) + size};
    }

    kv::KVBuffer Buffer(std::uint64_t id, std::uint8_t* address, std::size_t size,
                        std::uint32_t offset = 0)
    {
        kv::KVBuffer buffer;
        buffer.key = Key(id);
        buffer.buffer.region.memoryType = kv::MemoryType::HOST;
        buffer.buffer.region.addr = reinterpret_cast<std::uint64_t>(address);
        buffer.buffer.region.size = size;
        buffer.offset = offset;
        return buffer;
    }

    kv::IoOptions Options(std::string kvns = std::string{kKvns})
    {
        kv::IoOptions options;
        options.kvns = std::move(kvns);
        return options;
    }

    kv::TaskResult WaitTask(kv::TaskId taskId, std::uint64_t timeoutMs = kWaitTimeoutMs)
    {
        kv::TaskResult result;
        const kv::Status status = client_->Wait(taskId, timeoutMs, result);
        EXPECT_EQ(status.code, result.status.code);
        return result;
    }

    // Submits a store and blocks until it is done, failing the test on any error.
    void StoreOrFail(const std::vector<kv::KVBuffer>& entries,
                     const std::string& kvns = std::string{kKvns})
    {
        kv::TaskId taskId = kv::kInvalidTaskId;
        const kv::Status submitted = client_->StoreAsync(entries, taskId, Options(kvns));
        ASSERT_EQ(submitted.code, kv::StatusCode::OK) << submitted.message;
        const kv::TaskResult result = WaitTask(taskId);
        ASSERT_EQ(result.status.code, kv::StatusCode::OK) << result.status.message;
    }

    std::filesystem::path dir_;
    std::string ndsConfigPath_;
    std::vector<std::uint8_t> pool_;
    std::unique_ptr<kv::KvClient> client_;
    std::vector<kv::RegisteredMemory> registered_;
};

// ---------------------------------------------------------------------------------------
// Lifecycle and configuration
// ---------------------------------------------------------------------------------------

TEST_F(NdsKvClientTest, CreateKvClientReturnsClient)
{
    CreateClient();
    EXPECT_NE(dynamic_cast<kv::NDSKvClient*>(client_.get()), nullptr);
}

TEST_F(NdsKvClientTest, InitRequiresConfigPath)
{
    CreateClient();
    kv::KvClientConfig config = MakeConfig(1);
    config.attrs.erase(std::string{kConfigPathAttr});
    EXPECT_EQ(client_->Init(config).code, kv::StatusCode::INVALID_ARGUMENT);

    config.attrs[std::string{kConfigPathAttr}] = "";
    EXPECT_EQ(client_->Init(config).code, kv::StatusCode::INVALID_ARGUMENT);
}

TEST_F(NdsKvClientTest, InitRequiresBlockCount)
{
    CreateClient();
    kv::KvClientConfig config = MakeConfig(1);
    config.attrs.erase(std::string{kBlockCountAttr});
    EXPECT_EQ(client_->Init(config).code, kv::StatusCode::INVALID_ARGUMENT);
}

TEST_F(NdsKvClientTest, InitRejectsInvalidBlockCount)
{
    CreateClient();
    for (const std::string& value : {"abc", "0", "-1", "", "1x"}) {
        kv::KvClientConfig config = MakeConfig(1);
        config.attrs[std::string{kBlockCountAttr}] = value;
        EXPECT_EQ(client_->Init(config).code, kv::StatusCode::INVALID_ARGUMENT) << value;
    }
}

TEST_F(NdsKvClientTest, InitAcceptsLoadedConfigFile)
{
    const std::string configPath = WriteClientConfig(2);
    kv::KvClientConfig config;
    ASSERT_EQ(kv::KvClientConfig::LoadFromFile(configPath, config).code, kv::StatusCode::OK);
    ASSERT_EQ(config.attrs.count(std::string{kBlockCountAttr}), 1U);

    CreateClient();
    EXPECT_EQ(client_->Init(config).code, kv::StatusCode::OK);
    EXPECT_EQ(client_->RegisterRegions(PoolRegions(2), registered_).code, kv::StatusCode::OK);
    EXPECT_EQ(registered_.size(), 2U);
}

// ---------------------------------------------------------------------------------------
// Region registration
// ---------------------------------------------------------------------------------------

TEST_F(NdsKvClientTest, RegisterRegionsBeforeInitFails)
{
    CreateClient();
    EXPECT_EQ(client_->RegisterRegions(PoolRegions(1), registered_).code,
              kv::StatusCode::NOT_INITIALIZED);
    EXPECT_TRUE(registered_.empty());
}

TEST_F(NdsKvClientTest, RegisterRegionsBelowThresholdWaits)
{
    InitClient(2);

    const auto regions = PoolRegions(2);
    EXPECT_EQ(client_->RegisterRegions({regions.front()}, registered_).code, kv::StatusCode::OK);
    EXPECT_TRUE(registered_.empty());

    // Still waiting for the second region, so IO cannot run yet.
    kv::TaskId taskId = kv::kInvalidTaskId;
    EXPECT_EQ(client_->QueryAsync({Key(1)}, taskId, Options()).code, kv::StatusCode::BUFFER_NOT_REGISTERED);

    EXPECT_EQ(client_->RegisterRegions({regions.back()}, registered_).code, kv::StatusCode::OK);
    ASSERT_EQ(registered_.size(), 2U);
    EXPECT_EQ(registered_[0].handle, 1U);
    EXPECT_EQ(registered_[1].handle, 2U);
    EXPECT_EQ(registered_[0].tokenId, 0U);
    EXPECT_EQ(registered_[1].tokenId, 0U);
    EXPECT_EQ(registered_[0].region.addr, regions.front().addr);
    EXPECT_EQ(registered_[1].region.size, regions.back().size);
}

TEST_F(NdsKvClientTest, RegisterRegionsReachingThresholdInitializes)
{
    RegisterPool(1);
    ASSERT_EQ(registered_.size(), 1U);
    EXPECT_EQ(registered_.front().region.size, pool_.size());

    kv::TaskId taskId = kv::kInvalidTaskId;
    EXPECT_EQ(client_->QueryAsync({Key(1)}, taskId, Options()).code, kv::StatusCode::OK);
    EXPECT_EQ(WaitTask(taskId).status.code, kv::StatusCode::OK);
}

TEST_F(NdsKvClientTest, RegisterRegionsAcceptsMoreThanBlockCount)
{
    InitClient(2);
    const kv::Status status = client_->RegisterRegions(PoolRegions(4), registered_);
    ASSERT_EQ(status.code, kv::StatusCode::OK) << status.message;
    ASSERT_EQ(registered_.size(), 4U);
    for (std::size_t i = 0; i < registered_.size(); ++i) {
        EXPECT_EQ(registered_[i].handle, i + 1);
    }
}

TEST_F(NdsKvClientTest, RegisterRegionsAccumulatesAcrossCalls)
{
    InitClient(3);
    auto regions = PoolRegions(3);

    EXPECT_EQ(client_->RegisterRegions({regions[0], regions[1]}, registered_).code,
              kv::StatusCode::OK);
    EXPECT_TRUE(registered_.empty());
    EXPECT_EQ(client_->RegisterRegions({regions[2]}, registered_).code, kv::StatusCode::OK);
    ASSERT_EQ(registered_.size(), 3U);
    EXPECT_EQ(registered_[2].region.addr, regions[2].addr);
}

TEST_F(NdsKvClientTest, RegisterRegionsTwiceAfterSuccessFails)
{
    RegisterPool(1);
    const kv::Status status = client_->RegisterRegions(PoolRegions(1), registered_);
    EXPECT_EQ(status.code, kv::StatusCode::INVALID_ARGUMENT);
    EXPECT_NE(status.message.find("already registered"), std::string::npos);
}

TEST_F(NdsKvClientTest, RegisterRegionsRejectsInvalidRegion)
{
    InitClient(1);
    kv::MemoryRegion zeroSize;
    zeroSize.addr = reinterpret_cast<std::uint64_t>(pool_.data());
    zeroSize.size = 0;
    EXPECT_EQ(client_->RegisterRegions({zeroSize}, registered_).code,
              kv::StatusCode::INVALID_ARGUMENT);

    kv::MemoryRegion zeroAddress;
    zeroAddress.addr = 0;
    zeroAddress.size = kValueSize;
    EXPECT_EQ(client_->RegisterRegions({zeroAddress}, registered_).code,
              kv::StatusCode::INVALID_ARGUMENT);
}

TEST_F(NdsKvClientTest, UnregisterRegionsIsNoOp)
{
    RegisterPool(1);
    EXPECT_EQ(client_->UnregisterRegions({registered_.front().handle}).code, kv::StatusCode::OK);

    // Registration is still in effect: IO keeps working.
    kv::TaskId taskId = kv::kInvalidTaskId;
    EXPECT_EQ(client_->QueryAsync({Key(1)}, taskId, Options()).code, kv::StatusCode::OK);
    EXPECT_EQ(WaitTask(taskId).status.code, kv::StatusCode::OK);
}

TEST_F(NdsKvClientTest, ShutdownWaitsForPendingTasks)
{
    RegisterPool(1);

    std::promise<void> gate;
    auto gateFuture = gate.get_future().share();
    kv::IoOptions options = Options();
    options.prerequisite = [gateFuture]() {
        gateFuture.wait();
        return kv::Status::OK();
    };

    Stage(0, 32, 1);
    kv::TaskId taskId = kv::kInvalidTaskId;
    ASSERT_EQ(client_->StoreAsync({Buffer(1, Slot(0), 32)}, taskId, options).code,
              kv::StatusCode::OK);
    EXPECT_FALSE(client_->Check(taskId));

    gate.set_value();
    EXPECT_EQ(client_->Shutdown().code, kv::StatusCode::OK);
    // Shutdown drained the task, so its result is available right away.
    EXPECT_TRUE(client_->Check(taskId));
    EXPECT_EQ(WaitTask(taskId).status.code, kv::StatusCode::OK);
}

TEST_F(NdsKvClientTest, InitStartsDefaultWorkerPoolAndShutdownStopsIt)
{
    const std::size_t base = ThreadCount();
    if (base == 0) { GTEST_SKIP() << "/proc/self/task is not available"; }

    CreateClient();
    EXPECT_EQ(ThreadCount(), base);  // the constructor does not start workers

    InitClient(1);
    EXPECT_EQ(ThreadCount(), base + kDefaultWorkerCount);  // Init starts the pool

    EXPECT_EQ(client_->Shutdown().code, kv::StatusCode::OK);
    EXPECT_EQ(ThreadCount(), base);  // Shutdown joined every worker
    // Shutdown is idempotent and the destructor then has nothing left to join.
    EXPECT_EQ(client_->Shutdown().code, kv::StatusCode::OK);
    client_.reset();
    EXPECT_EQ(ThreadCount(), base);
}

TEST_F(NdsKvClientTest, DestructorStopsWorkerPoolWithoutShutdown)
{
    const std::size_t base = ThreadCount();
    if (base == 0) { GTEST_SKIP() << "/proc/self/task is not available"; }

    InitClient(1);
    ASSERT_EQ(ThreadCount(), base + kDefaultWorkerCount);
    client_.reset();
    EXPECT_EQ(ThreadCount(), base);
}

TEST_F(NdsKvClientTest, WorkerPoolSizeComesFromConfigFile)
{
    const std::size_t base = ThreadCount();
    if (base == 0) { GTEST_SKIP() << "/proc/self/task is not available"; }

    // client.worker_thread_num=2 in the config file lands in attrs["worker_thread_num"].
    const std::string configPath = WriteClientConfig(1, "client.worker_thread_num=2\n");
    kv::KvClientConfig config;
    ASSERT_EQ(kv::KvClientConfig::LoadFromFile(configPath, config).code, kv::StatusCode::OK);
    ASSERT_EQ(config.attrs.at("worker_thread_num"), "2");

    CreateClient();
    ASSERT_EQ(client_->Init(config).code, kv::StatusCode::OK);
    EXPECT_EQ(ThreadCount(), base + 2);
    EXPECT_EQ(client_->Shutdown().code, kv::StatusCode::OK);
    EXPECT_EQ(ThreadCount(), base);
}

TEST_F(NdsKvClientTest, WorkerPoolSizeIsClampedToMaximum)
{
    const std::size_t base = ThreadCount();
    if (base == 0) { GTEST_SKIP() << "/proc/self/task is not available"; }

    InitClient(1, 100, std::to_string(kMaxWorkerCount * 8));
    EXPECT_EQ(ThreadCount(), base + kMaxWorkerCount);
    EXPECT_EQ(client_->Shutdown().code, kv::StatusCode::OK);
    EXPECT_EQ(ThreadCount(), base);
}

TEST_F(NdsKvClientTest, InvalidWorkerPoolSizeIsRejected)
{
    const std::size_t base = ThreadCount();
    if (base == 0) { GTEST_SKIP() << "/proc/self/task is not available"; }

    for (const std::string& value : {"0", "abc", "-2", "2x", ""}) {
        CreateClient();
        kv::KvClientConfig config = MakeConfig(1);
        config.attrs["worker_thread_num"] = value;
        EXPECT_EQ(client_->Init(config).code, kv::StatusCode::INVALID_ARGUMENT) << value;
        // A rejected Init leaves the client without workers.
        EXPECT_EQ(ThreadCount(), base) << value;
        client_.reset();
    }
}

TEST_F(NdsKvClientTest, WorkerPoolRunsTasksConcurrently)
{
    RegisterPool(1, "2");

    std::atomic<int> entered{0};
    std::promise<void> releaseGate;
    auto release = releaseGate.get_future().share();
    std::promise<void> bothEntered;
    auto both = bothEntered.get_future();

    kv::IoOptions options = Options();
    options.prerequisite = [&entered, &bothEntered, release]() {
        // Reach here while the other task is still blocked in its own prerequisite.
        if (entered.fetch_add(1) + 1 == 2) { bothEntered.set_value(); }
        release.wait();
        return kv::Status::OK();
    };

    Stage(0, 32, 1);
    Stage(1, 32, 2);
    kv::TaskId first = kv::kInvalidTaskId;
    kv::TaskId second = kv::kInvalidTaskId;
    ASSERT_EQ(client_->StoreAsync({Buffer(1, Slot(0), 32)}, first, options).code,
              kv::StatusCode::OK);
    ASSERT_EQ(client_->StoreAsync({Buffer(2, Slot(1), 32)}, second, options).code,
              kv::StatusCode::OK);

    // With a single worker the second prerequisite could not start before the first returns.
    EXPECT_EQ(both.wait_for(std::chrono::seconds(5)), std::future_status::ready);

    releaseGate.set_value();
    EXPECT_EQ(WaitTask(first).status.code, kv::StatusCode::OK);
    EXPECT_EQ(WaitTask(second).status.code, kv::StatusCode::OK);
    EXPECT_EQ(NDS::memory::BlockCount(), 2U);
}

TEST_F(NdsKvClientTest, IoAfterShutdownFails)
{
    RegisterPool(1);
    Stage(0, 32, 1);
    Stage(1, 32, 2);
    kv::TaskId storeId = kv::kInvalidTaskId;
    ASSERT_EQ(client_->StoreAsync({Buffer(1, Slot(0), 32)}, storeId, Options()).code,
              kv::StatusCode::OK);
    EXPECT_EQ(WaitTask(storeId).status.code, kv::StatusCode::OK);

    ASSERT_EQ(client_->Shutdown().code, kv::StatusCode::OK);

    // Shutdown is terminal: the worker is gone, so neither IO nor a second Init is accepted.
    kv::TaskId taskId = kv::kInvalidTaskId;
    EXPECT_EQ(client_->QueryAsync({Key(1)}, taskId, Options()).code,
              kv::StatusCode::NOT_INITIALIZED);
    EXPECT_EQ(client_->LoadAsync({Buffer(1, Slot(1), 32)}, taskId, Options()).code,
              kv::StatusCode::NOT_INITIALIZED);
    EXPECT_EQ(client_->StoreAsync({Buffer(1, Slot(1), 32)}, taskId, Options()).code,
              kv::StatusCode::NOT_INITIALIZED);
    EXPECT_EQ(client_->DeleteAsync({Key(1)}, taskId, Options()).code,
              kv::StatusCode::NOT_INITIALIZED);
    EXPECT_EQ(client_->RegisterRegions(PoolRegions(1), registered_).code,
              kv::StatusCode::NOT_INITIALIZED);
    EXPECT_EQ(client_->Init(MakeConfig(1)).code, kv::StatusCode::NOT_INITIALIZED);
    EXPECT_EQ(taskId, kv::kInvalidTaskId);
}

TEST_F(NdsKvClientTest, ShutdownWithoutInitIsTerminal)
{
    CreateClient();
    EXPECT_EQ(client_->Shutdown().code, kv::StatusCode::OK);
    EXPECT_EQ(client_->Init(MakeConfig(1)).code, kv::StatusCode::NOT_INITIALIZED);
    kv::TaskId taskId = kv::kInvalidTaskId;
    EXPECT_EQ(client_->QueryAsync({Key(1)}, taskId, Options()).code,
              kv::StatusCode::NOT_INITIALIZED);
}

// ---------------------------------------------------------------------------------------
// Readiness and argument validation
// ---------------------------------------------------------------------------------------

TEST_F(NdsKvClientTest, IoBeforeInitFails)
{
    CreateClient();
    kv::TaskId taskId = kv::kInvalidTaskId;
    EXPECT_EQ(client_->QueryAsync({Key(1)}, taskId, Options()).code, kv::StatusCode::NOT_INITIALIZED);
    Stage(0, 32, 1);
    EXPECT_EQ(client_->LoadAsync({Buffer(1, Slot(0), 32)}, taskId, Options()).code,
              kv::StatusCode::NOT_INITIALIZED);
    EXPECT_EQ(client_->StoreAsync({Buffer(1, Slot(0), 32)}, taskId, Options()).code,
              kv::StatusCode::NOT_INITIALIZED);
    EXPECT_EQ(client_->DeleteAsync({Key(1)}, taskId, Options()).code, kv::StatusCode::NOT_INITIALIZED);
}

TEST_F(NdsKvClientTest, IoAfterInitBeforeRegistrationFails)
{
    InitClient(1);
    kv::TaskId taskId = kv::kInvalidTaskId;
    EXPECT_EQ(client_->QueryAsync({Key(1)}, taskId, Options()).code, kv::StatusCode::BUFFER_NOT_REGISTERED);
    Stage(0, 32, 1);
    EXPECT_EQ(client_->LoadAsync({Buffer(1, Slot(0), 32)}, taskId, Options()).code,
              kv::StatusCode::BUFFER_NOT_REGISTERED);
    EXPECT_EQ(client_->StoreAsync({Buffer(1, Slot(0), 32)}, taskId, Options()).code,
              kv::StatusCode::BUFFER_NOT_REGISTERED);

    // Delete needs no storage access, so it only requires Init().
    EXPECT_EQ(client_->DeleteAsync({Key(1)}, taskId, Options()).code, kv::StatusCode::OK);
    EXPECT_EQ(WaitTask(taskId).status.code, kv::StatusCode::OK);
}

TEST_F(NdsKvClientTest, EmptyInputIsRejected)
{
    RegisterPool(1);
    kv::TaskId taskId = kv::kInvalidTaskId;
    EXPECT_EQ(client_->QueryAsync({}, taskId, Options()).code, kv::StatusCode::INVALID_ARGUMENT);
    EXPECT_EQ(client_->LoadAsync({}, taskId, Options()).code, kv::StatusCode::INVALID_ARGUMENT);
    EXPECT_EQ(client_->StoreAsync({}, taskId, Options()).code, kv::StatusCode::INVALID_ARGUMENT);
    EXPECT_EQ(client_->DeleteAsync({}, taskId, Options()).code, kv::StatusCode::INVALID_ARGUMENT);
    EXPECT_EQ(taskId, kv::kInvalidTaskId);
}

TEST_F(NdsKvClientTest, EmptyKvnsIsRejected)
{
    RegisterPool(1);
    Stage(0, 32, 1);
    kv::TaskId taskId = kv::kInvalidTaskId;
    EXPECT_EQ(client_->QueryAsync({Key(1)}, taskId, Options("")).code,
              kv::StatusCode::INVALID_ARGUMENT);
    EXPECT_EQ(client_->LoadAsync({Buffer(1, Slot(0), 32)}, taskId, Options("")).code,
              kv::StatusCode::INVALID_ARGUMENT);
    EXPECT_EQ(client_->StoreAsync({Buffer(1, Slot(0), 32)}, taskId, Options("")).code,
              kv::StatusCode::INVALID_ARGUMENT);
    EXPECT_EQ(client_->DeleteAsync({Key(1)}, taskId, Options("")).code,
              kv::StatusCode::INVALID_ARGUMENT);
}

TEST_F(NdsKvClientTest, StringKeysAreRejected)
{
    RegisterPool(1);
    const kv::CacheKey stringKey = kv::CacheKey::FromString("engine-key");
    kv::KVBuffer entry = Buffer(1, Slot(0), 32);
    entry.key = stringKey;

    kv::TaskId taskId = kv::kInvalidTaskId;
    EXPECT_EQ(client_->QueryAsync({Key(1), stringKey}, taskId, Options()).code,
              kv::StatusCode::INVALID_ARGUMENT);
    EXPECT_EQ(client_->LoadAsync({entry}, taskId, Options()).code, kv::StatusCode::INVALID_ARGUMENT);
    EXPECT_EQ(client_->StoreAsync({entry}, taskId, Options()).code, kv::StatusCode::INVALID_ARGUMENT);
    EXPECT_EQ(client_->DeleteAsync({stringKey}, taskId, Options()).code, kv::StatusCode::INVALID_ARGUMENT);
}

TEST_F(NdsKvClientTest, ZeroLengthBufferIsRejected)
{
    RegisterPool(1);
    kv::TaskId taskId = kv::kInvalidTaskId;
    EXPECT_EQ(client_->LoadAsync({Buffer(1, Slot(0), 0)}, taskId, Options()).code,
              kv::StatusCode::INVALID_ARGUMENT);
    EXPECT_EQ(client_->StoreAsync({Buffer(1, Slot(0), 0)}, taskId, Options()).code,
              kv::StatusCode::INVALID_ARGUMENT);
}

TEST_F(NdsKvClientTest, MultiSegmentMustStartAtSlotOffsetZero)
{
    RegisterPool(1);
    Stage(0, 32, 1);
    Stage(1, 32, 2);
    const std::vector<kv::KVBuffer> entries{Buffer(1, Slot(0), 32, 16),
                                            Buffer(1, Slot(1), 32, 48)};
    kv::TaskId taskId = kv::kInvalidTaskId;
    EXPECT_EQ(client_->LoadAsync(entries, taskId, Options()).code, kv::StatusCode::INVALID_ARGUMENT);
    EXPECT_EQ(client_->StoreAsync(entries, taskId, Options()).code, kv::StatusCode::INVALID_ARGUMENT);
}

TEST_F(NdsKvClientTest, MultiSegmentMustBeContiguous)
{
    RegisterPool(1);
    Stage(0, 32, 1);
    Stage(1, 32, 2);
    const std::vector<kv::KVBuffer> entries{Buffer(1, Slot(0), 32, 0),
                                            Buffer(1, Slot(1), 32, 64)};
    kv::TaskId taskId = kv::kInvalidTaskId;
    EXPECT_EQ(client_->LoadAsync(entries, taskId, Options()).code, kv::StatusCode::INVALID_ARGUMENT);
    EXPECT_EQ(client_->StoreAsync(entries, taskId, Options()).code, kv::StatusCode::INVALID_ARGUMENT);
}

// Once any block has several segments the whole request uses the segmented API, whose block
// segments always start at slot offset 0 - including blocks with a single entry.
TEST_F(NdsKvClientTest, SegmentedBatchRequiresZeroOffsetForEveryBlock)
{
    RegisterPool(1);
    Stage(0, 32, 1);
    Stage(1, 32, 2);
    Stage(2, 32, 3);
    const std::vector<kv::KVBuffer> offsetEntries{Buffer(1, Slot(0), 32, 0),
                                                 Buffer(1, Slot(1), 32, 32),
                                                 Buffer(2, Slot(2), 32, 16)};
    kv::TaskId taskId = kv::kInvalidTaskId;
    EXPECT_EQ(client_->StoreAsync(offsetEntries, taskId, Options()).code,
              kv::StatusCode::INVALID_ARGUMENT);

    const std::vector<kv::KVBuffer> zeroEntries{Buffer(1, Slot(0), 32, 0),
                                                Buffer(1, Slot(1), 32, 32),
                                                Buffer(2, Slot(2), 32, 0)};
    kv::TaskId stored = kv::kInvalidTaskId;
    ASSERT_EQ(client_->StoreAsync(zeroEntries, stored, Options()).code, kv::StatusCode::OK);
    EXPECT_EQ(WaitTask(stored).status.code, kv::StatusCode::OK);
    EXPECT_EQ(NDS::memory::BlockCount(), 2U);
}

// ---------------------------------------------------------------------------------------
// Query
// ---------------------------------------------------------------------------------------

TEST_F(NdsKvClientTest, QueryAllKeysExist)
{
    RegisterPool(1);
    Stage(0, 32, 1);
    Stage(1, 32, 2);
    StoreOrFail({Buffer(1, Slot(0), 32), Buffer(2, Slot(1), 32)});

    kv::TaskId taskId = kv::kInvalidTaskId;
    ASSERT_EQ(client_->QueryAsync({Key(1), Key(2)}, taskId, Options()).code,
              kv::StatusCode::OK);
    const kv::TaskResult result = WaitTask(taskId);
    ASSERT_EQ(result.status.code, kv::StatusCode::OK);
    ASSERT_TRUE(result.queryResult.has_value());
    EXPECT_EQ(result.queryResult->prefixHitKeys, 2U);
    EXPECT_EQ(result.queryResult->exists, (std::vector<std::uint8_t>{1, 1}));
    EXPECT_TRUE(result.queryResult->valueSizes.empty());
    ASSERT_EQ(result.entryStatus.size(), 2U);
    EXPECT_EQ(result.entryStatus[0].code, kv::StatusCode::ENTRY_KEY_EXIST);
    EXPECT_EQ(result.entryStatus[1].code, kv::StatusCode::ENTRY_KEY_EXIST);
}

TEST_F(NdsKvClientTest, QueryStopsAtFirstMissingKey)
{
    RegisterPool(1);
    Stage(0, 32, 1);
    Stage(1, 32, 2);
    Stage(2, 32, 3);
    StoreOrFail({Buffer(1, Slot(0), 32), Buffer(2, Slot(1), 32), Buffer(4, Slot(2), 32)});

    kv::TaskId taskId = kv::kInvalidTaskId;
    ASSERT_EQ(client_->QueryAsync({Key(1), Key(2), Key(3), Key(4)}, taskId, Options()).code,
              kv::StatusCode::OK);
    const kv::TaskResult result = WaitTask(taskId);
    ASSERT_EQ(result.status.code, kv::StatusCode::OK);
    ASSERT_TRUE(result.queryResult.has_value());
    // isExists stops at the first miss: key 3 is absent, so key 4 is reported absent too.
    EXPECT_EQ(result.queryResult->prefixHitKeys, 2U);
    EXPECT_EQ(result.queryResult->exists, (std::vector<std::uint8_t>{1, 1, 0, 0}));
    ASSERT_EQ(result.entryStatus.size(), 4U);
    EXPECT_EQ(result.entryStatus[0].code, kv::StatusCode::ENTRY_KEY_EXIST);
    EXPECT_EQ(result.entryStatus[1].code, kv::StatusCode::ENTRY_KEY_EXIST);
    EXPECT_EQ(result.entryStatus[2].code, kv::StatusCode::ENTRY_KEY_NOT_EXIST);
    EXPECT_EQ(result.entryStatus[3].code, kv::StatusCode::ENTRY_KEY_NOT_EXIST);
}

TEST_F(NdsKvClientTest, QueryWithoutStoredKeysSucceeds)
{
    RegisterPool(1);
    kv::TaskId taskId = kv::kInvalidTaskId;
    ASSERT_EQ(client_->QueryAsync({Key(7), Key(8)}, taskId, Options()).code, kv::StatusCode::OK);
    const kv::TaskResult result = WaitTask(taskId);
    ASSERT_EQ(result.status.code, kv::StatusCode::OK);
    ASSERT_TRUE(result.queryResult.has_value());
    EXPECT_EQ(result.queryResult->prefixHitKeys, 0U);
    EXPECT_EQ(result.queryResult->exists, (std::vector<std::uint8_t>{0, 0}));
    EXPECT_EQ(result.entryStatus[0].code, kv::StatusCode::ENTRY_KEY_NOT_EXIST);
}

TEST_F(NdsKvClientTest, QueryIsolatesNamespaces)
{
    RegisterPool(1);
    Stage(0, 32, 1);
    StoreOrFail({Buffer(1, Slot(0), 32)}, "ns-a");

    kv::TaskId taskId = kv::kInvalidTaskId;
    ASSERT_EQ(client_->QueryAsync({Key(1)}, taskId, Options("ns-a")).code, kv::StatusCode::OK);
    EXPECT_EQ(WaitTask(taskId).queryResult->prefixHitKeys, 1U);

    ASSERT_EQ(client_->QueryAsync({Key(1)}, taskId, Options("ns-b")).code, kv::StatusCode::OK);
    EXPECT_EQ(WaitTask(taskId).queryResult->prefixHitKeys, 0U);
}

// ---------------------------------------------------------------------------------------
// Load / Store
// ---------------------------------------------------------------------------------------

TEST_F(NdsKvClientTest, StoreThenLoadRoundtrip)
{
    RegisterPool(1);
    Stage(0, 64, 10);
    Stage(1, 128, 20);
    Stage(2, 16, 30);
    const std::vector<std::uint8_t> first = Bytes(0, 64);
    const std::vector<std::uint8_t> second = Bytes(1, 128);
    const std::vector<std::uint8_t> third = Bytes(2, 16);

    StoreOrFail({Buffer(1, Slot(0), 64), Buffer(2, Slot(1), 128), Buffer(3, Slot(2), 16)});
    ASSERT_EQ(NDS::memory::BlockCount(), 3U);

    // Read into fresh slots so the comparison proves data travelled through libndskv.
    kv::TaskId taskId = kv::kInvalidTaskId;
    const kv::Status submitted = client_->LoadAsync(
        {Buffer(1, Slot(4), 64), Buffer(2, Slot(5), 128), Buffer(3, Slot(6), 16)}, taskId,
        Options());
    ASSERT_EQ(submitted.code, kv::StatusCode::OK) << submitted.message;
    const kv::TaskResult result = WaitTask(taskId);
    ASSERT_EQ(result.status.code, kv::StatusCode::OK) << result.status.message;
    ASSERT_EQ(result.entryStatus.size(), 3U);
    for (const auto& entryStatus : result.entryStatus) {
        EXPECT_EQ(entryStatus.code, kv::StatusCode::OK);
    }
    EXPECT_EQ(Bytes(4, 64), first);
    EXPECT_EQ(Bytes(5, 128), second);
    EXPECT_EQ(Bytes(6, 16), third);
}

TEST_F(NdsKvClientTest, StoreAndLoadWithOffset)
{
    RegisterPool(1);
    Stage(0, 64, 40);
    const std::vector<std::uint8_t> payload = Bytes(0, 64);

    StoreOrFail({Buffer(1, Slot(0), 64, 1024)});

    kv::TaskId taskId = kv::kInvalidTaskId;
    ASSERT_EQ(client_->LoadAsync({Buffer(1, Slot(1), 64, 1024)}, taskId, Options()).code, kv::StatusCode::OK);
    EXPECT_EQ(WaitTask(taskId).status.code, kv::StatusCode::OK);
    EXPECT_EQ(Bytes(1, 64), payload);

    // Bytes below the written range of the slot were never written and read back as zeroes.
    ASSERT_EQ(client_->LoadAsync({Buffer(1, Slot(2), 1024)}, taskId, Options()).code, kv::StatusCode::OK);
    EXPECT_EQ(WaitTask(taskId).status.code, kv::StatusCode::OK);
    const std::vector<std::uint8_t> head{Slot(2), Slot(2) + 1024};
    EXPECT_EQ(std::count(head.begin(), head.end(), 0), 1024);
}

TEST_F(NdsKvClientTest, LoadMissingKeyFails)
{
    RegisterPool(1);
    kv::TaskId taskId = kv::kInvalidTaskId;
    ASSERT_EQ(client_->LoadAsync({Buffer(42, Slot(0), 32)}, taskId, Options()).code, kv::StatusCode::OK);
    const kv::TaskResult result = WaitTask(taskId);
    // libndskv only reports the number of failed blocks, so the whole task fails.
    EXPECT_EQ(result.status.code, kv::StatusCode::IO_ERROR);
    ASSERT_EQ(result.entryStatus.size(), 1U);
    EXPECT_EQ(result.entryStatus[0].code, kv::StatusCode::IO_ERROR);
}

TEST_F(NdsKvClientTest, LoadPartiallyMissingKeysFailsWholeTask)
{
    RegisterPool(1);
    Stage(0, 32, 1);
    StoreOrFail({Buffer(1, Slot(0), 32)});

    kv::TaskId taskId = kv::kInvalidTaskId;
    ASSERT_EQ(client_->LoadAsync({Buffer(1, Slot(1), 32), Buffer(2, Slot(2), 32)}, taskId, Options()).code,
              kv::StatusCode::OK);
    const kv::TaskResult result = WaitTask(taskId);
    // No PARTIAL_FAILED: a batch with any failed block fails as a whole.
    EXPECT_EQ(result.status.code, kv::StatusCode::IO_ERROR);
    ASSERT_EQ(result.entryStatus.size(), 2U);
    EXPECT_EQ(result.entryStatus[0].code, kv::StatusCode::IO_ERROR);
    EXPECT_EQ(result.entryStatus[1].code, kv::StatusCode::IO_ERROR);
}

TEST_F(NdsKvClientTest, MultiSegmentStoreThenLoad)
{
    RegisterPool(1);
    Stage(0, 32, 50);
    Stage(1, 64, 70);
    const std::vector<std::uint8_t> head = Bytes(0, 32);
    const std::vector<std::uint8_t> tail = Bytes(1, 64);

    // Two segments of one block: slot bytes [0,32) then [32,96).
    StoreOrFail({Buffer(1, Slot(0), 32, 0), Buffer(1, Slot(1), 64, 32)});
    ASSERT_EQ(NDS::memory::BlockCount(), 1U);

    kv::TaskId taskId = kv::kInvalidTaskId;
    ASSERT_EQ(client_->LoadAsync({Buffer(1, Slot(2), 32, 0), Buffer(1, Slot(3), 64, 32)},
                                 taskId, Options())
                  .code,
              kv::StatusCode::OK);
    const kv::TaskResult result = WaitTask(taskId);
    ASSERT_EQ(result.status.code, kv::StatusCode::OK) << result.status.message;
    EXPECT_EQ(result.entryStatus.size(), 2U);
    EXPECT_EQ(Bytes(2, 32), head);
    EXPECT_EQ(Bytes(3, 64), tail);
}

TEST_F(NdsKvClientTest, MultiSegmentSortsEntriesByOffset)
{
    RegisterPool(1);
    Stage(0, 32, 5);
    Stage(1, 64, 9);
    const std::vector<std::uint8_t> head = Bytes(0, 32);
    const std::vector<std::uint8_t> tail = Bytes(1, 64);

    // Input order is reversed: the client sorts segments by offset before the IO.
    StoreOrFail({Buffer(1, Slot(1), 64, 32), Buffer(1, Slot(0), 32, 0)});
    ASSERT_EQ(NDS::memory::BlockCount(), 1U);

    kv::TaskId taskId = kv::kInvalidTaskId;
    ASSERT_EQ(client_->LoadAsync({Buffer(1, Slot(2), 32, 0), Buffer(1, Slot(3), 64, 32)},
                                 taskId, Options())
                  .code,
              kv::StatusCode::OK);
    ASSERT_EQ(WaitTask(taskId).status.code, kv::StatusCode::OK);
    EXPECT_EQ(Bytes(2, 32), head);
    EXPECT_EQ(Bytes(3, 64), tail);
}

TEST_F(NdsKvClientTest, StoreBeyondValueSizeFails)
{
    RegisterPool(1);
    Stage(0, kValueSize, 1);
    kv::TaskId taskId = kv::kInvalidTaskId;
    ASSERT_EQ(client_->StoreAsync({Buffer(1, Slot(0), kValueSize + 1)}, taskId, Options()).code,
              kv::StatusCode::OK);
    const kv::TaskResult result = WaitTask(taskId);
    EXPECT_EQ(result.status.code, kv::StatusCode::IO_ERROR);
    EXPECT_EQ(result.entryStatus.front().code, kv::StatusCode::IO_ERROR);
}

TEST_F(NdsKvClientTest, KeyEncodingIsLittleEndian)
{
    RegisterPool(1);
    Stage(0, 32, 3);
    const std::vector<std::uint8_t> payload = Bytes(0, 32);

    // BinaryKey{1,0,0,0,0,0,0,0} must map to blockIdLow 1 on every host.
    StoreOrFail({Buffer(1, Slot(0), 32)});
    const std::uint32_t nsid = kv::KvNamespaceToNsid(std::string{kKvns});
    EXPECT_EQ(kv::BinaryKeyToBlockIdLow(MakeBinaryKey(1)), 1U);
    EXPECT_EQ(NDS::get(1, 0, Slot(1), 0, 32, nsid), 0);
    EXPECT_EQ(Bytes(1, 32), payload);
    // The big-endian reading of the same bytes is not the block that was written.
    EXPECT_NE(NDS::get(0x0100000000000000ULL, 0, Slot(2), 0, 32, nsid), 0);
}

// ---------------------------------------------------------------------------------------
// Delete
// ---------------------------------------------------------------------------------------

TEST_F(NdsKvClientTest, DeleteCompletesWithoutRemovingData)
{
    RegisterPool(1);
    Stage(0, 32, 1);
    StoreOrFail({Buffer(1, Slot(0), 32)});

    kv::TaskId taskId = kv::kInvalidTaskId;
    ASSERT_EQ(client_->DeleteAsync({Key(1), Key(2)}, taskId, Options()).code, kv::StatusCode::OK);
    const kv::TaskResult result = WaitTask(taskId);
    ASSERT_EQ(result.status.code, kv::StatusCode::OK);
    ASSERT_EQ(result.entryStatus.size(), 2U);
    EXPECT_EQ(result.entryStatus[0].code, kv::StatusCode::OK);
    EXPECT_EQ(result.entryStatus[1].code, kv::StatusCode::OK);

    // libndskv has no delete: the block is still there.
    EXPECT_EQ(NDS::memory::BlockCount(), 1U);
}

// ---------------------------------------------------------------------------------------
// Task mechanics
// ---------------------------------------------------------------------------------------

TEST_F(NdsKvClientTest, CheckReportsCompletedAndUnknownTasks)
{
    RegisterPool(1);
    Stage(0, 32, 1);
    kv::TaskId taskId = kv::kInvalidTaskId;
    ASSERT_EQ(client_->StoreAsync({Buffer(1, Slot(0), 32)}, taskId, Options()).code, kv::StatusCode::OK);
    EXPECT_EQ(WaitTask(taskId).status.code, kv::StatusCode::OK);
    EXPECT_TRUE(client_->Check(taskId));  // consumed by Wait, still reported as completed
    EXPECT_TRUE(client_->Check(kv::kInvalidTaskId));
    EXPECT_TRUE(client_->Check(123456));
}

TEST_F(NdsKvClientTest, WaitUnknownTaskFails)
{
    RegisterPool(1);
    kv::TaskResult result;
    EXPECT_EQ(client_->Wait(123456, kWaitTimeoutMs, result).code, kv::StatusCode::TASK_NOT_FOUND);
    EXPECT_EQ(result.status.code, kv::StatusCode::TASK_NOT_FOUND);
    EXPECT_EQ(client_->Wait(kv::kInvalidTaskId, kWaitTimeoutMs, result).code,
              kv::StatusCode::TASK_NOT_FOUND);
}

TEST_F(NdsKvClientTest, WaitTimeoutConsumesTask)
{
    RegisterPool(1);
    std::promise<void> gate;
    auto gateFuture = gate.get_future().share();
    kv::IoOptions options = Options();
    options.prerequisite = [gateFuture]() {
        gateFuture.wait();
        return kv::Status::OK();
    };

    Stage(0, 32, 1);
    kv::TaskId taskId = kv::kInvalidTaskId;
    ASSERT_EQ(client_->StoreAsync({Buffer(1, Slot(0), 32)}, taskId, options).code,
              kv::StatusCode::OK);

    kv::TaskResult result;
    EXPECT_EQ(client_->Wait(taskId, 1, result).code, kv::StatusCode::TIMEOUT);
    EXPECT_EQ(result.status.code, kv::StatusCode::TIMEOUT);

    // Consumed on timeout: the result cannot be collected afterwards.
    EXPECT_EQ(client_->Wait(taskId, kWaitTimeoutMs, result).code, kv::StatusCode::TASK_NOT_FOUND);

    // Release the prerequisite and drain the client so teardown cannot race the IO.
    gate.set_value();
    EXPECT_EQ(client_->Shutdown().code, kv::StatusCode::OK);
}

TEST_F(NdsKvClientTest, WaitZeroTimeoutUsesConfiguredDefault)
{
    InitClient(1, /*defaultWaitMs=*/1);
    ASSERT_EQ(client_->RegisterRegions(PoolRegions(1), registered_).code, kv::StatusCode::OK);

    std::promise<void> gate;
    auto gateFuture = gate.get_future().share();
    kv::IoOptions options = Options();
    options.prerequisite = [gateFuture]() {
        gateFuture.wait();
        return kv::Status::OK();
    };

    Stage(0, 32, 1);
    kv::TaskId taskId = kv::kInvalidTaskId;
    ASSERT_EQ(client_->StoreAsync({Buffer(1, Slot(0), 32)}, taskId, options).code,
              kv::StatusCode::OK);
    kv::TaskResult result;
    EXPECT_EQ(client_->Wait(taskId, 0, result).code, kv::StatusCode::TIMEOUT);

    gate.set_value();
    EXPECT_EQ(client_->Shutdown().code, kv::StatusCode::OK);
}

TEST_F(NdsKvClientTest, PrerequisiteRunsBeforeStore)
{
    RegisterPool(1);
    Stage(0, 32, 1);

    std::atomic<std::thread::id> prerequisiteThread{};
    kv::IoOptions options = Options();
    options.prerequisite = [&prerequisiteThread]() {
        prerequisiteThread = std::this_thread::get_id();
        return kv::Status::OK();
    };

    kv::TaskId taskId = kv::kInvalidTaskId;
    ASSERT_EQ(client_->StoreAsync({Buffer(1, Slot(0), 32)}, taskId, options).code,
              kv::StatusCode::OK);
    EXPECT_EQ(WaitTask(taskId).status.code, kv::StatusCode::OK);
    // The prerequisite runs on the client worker, not on the submitting thread.
    EXPECT_NE(prerequisiteThread.load(), std::this_thread::get_id());
    EXPECT_EQ(NDS::memory::BlockCount(), 1U);
}

TEST_F(NdsKvClientTest, PrerequisiteFailureSkipsIo)
{
    RegisterPool(1);
    Stage(0, 32, 1);

    kv::IoOptions options = Options();
    options.prerequisite = []() {
        return kv::Status::Error(kv::StatusCode::CONNECTION_ERROR, "gate closed");
    };

    kv::TaskId taskId = kv::kInvalidTaskId;
    ASSERT_EQ(client_->StoreAsync({Buffer(1, Slot(0), 32)}, taskId, options).code,
              kv::StatusCode::OK);
    const kv::TaskResult result = WaitTask(taskId);
    EXPECT_EQ(result.status.code, kv::StatusCode::CONNECTION_ERROR);
    EXPECT_TRUE(result.entryStatus.empty());
    EXPECT_EQ(NDS::memory::BlockCount(), 0U);
}

TEST_F(NdsKvClientTest, PrerequisiteExceptionBecomesInternalError)
{
    RegisterPool(1);
    Stage(0, 32, 1);

    kv::IoOptions options = Options();
    options.prerequisite = []() -> kv::Status { throw std::runtime_error{"boom"}; };

    kv::TaskId taskId = kv::kInvalidTaskId;
    ASSERT_EQ(client_->StoreAsync({Buffer(1, Slot(0), 32)}, taskId, options).code,
              kv::StatusCode::OK);
    const kv::TaskResult result = WaitTask(taskId);
    EXPECT_EQ(result.status.code, kv::StatusCode::INTERNAL_ERROR);
    EXPECT_EQ(NDS::memory::BlockCount(), 0U);
}

TEST_F(NdsKvClientTest, ConcurrentSubmitsComplete)
{
    RegisterPool(1);
    constexpr std::size_t kThreads = 8;
    std::vector<kv::TaskId> taskIds(kThreads * 2, kv::kInvalidTaskId);
    std::vector<std::uint8_t> payload(kThreads * 2);

    for (std::size_t i = 0; i < payload.size(); ++i) {
        payload[i] = static_cast<std::uint8_t>(i);
    }

    std::vector<std::thread> threads;
    threads.reserve(kThreads);
    for (std::size_t t = 0; t < kThreads; ++t) {
        threads.emplace_back([this, t, &taskIds, &payload] {
            for (std::size_t k = 0; k < 2; ++k) {
                const std::size_t index = t * 2 + k;
                std::memcpy(Slot(index), &payload[index], 1);
                const kv::Status status =
                    client_->StoreAsync({Buffer(1000 + index, Slot(index), 1)},
                                        taskIds[index], Options());
                EXPECT_EQ(status.code, kv::StatusCode::OK);
            }
        });
    }
    for (auto& thread : threads) { thread.join(); }

    // The stores run asynchronously: wait for every task before inspecting the backend.
    for (const kv::TaskId taskId : taskIds) {
        ASSERT_NE(taskId, kv::kInvalidTaskId);
        EXPECT_EQ(WaitTask(taskId).status.code, kv::StatusCode::OK);
    }
    EXPECT_EQ(NDS::memory::BlockCount(), kThreads * 2);
}

}  // namespace
