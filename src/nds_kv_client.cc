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

// NDSKvClient: kv::KvClient on top of the libndskv C++ API (NDS::*).
//
// The class comment in nds_kv_client.h documents the semantics callers have to know about
// (region registration, all-or-nothing batch results, no delete/shutdown support, single
// worker execution). This file implements them on top of the synchronous NDS::* calls.
#include "nds_kv_client.h"

#include <algorithm>
#include <charconv>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <string>
#include <system_error>
#include <unordered_map>
#include <utility>
#include <vector>

#include "kv_namespace_hash.h"
#include "nds_interface.h"

#if defined(__linux__)
#include <pthread.h>
#endif

namespace kv {
namespace {

// Used as the wait timeout when neither Wait(timeoutMs) nor the config supply one.
constexpr std::uint64_t kFallbackWaitTimeoutMs = 100;
// libndskv only exposes 80-bit block keys; the client uses the low 64 bits.
constexpr std::uint16_t kBlockIdHigh = 0;
constexpr std::uint32_t kRegisteredTokenId = 0;

constexpr const char* kConfigPathAttr = "view.config_path";
constexpr const char* kBlockCountAttr = "contiguous_block_affinity.block_count";
constexpr const char* kWorkerCountAttr = "worker_thread_num";

// Worker pool sizing: libndskv exposes only blocking calls, so IO overlaps only across
// threads. The count comes from the `worker_thread_num` attr (see LoadFromFile) and is
// clamped to a sane upper bound.
constexpr std::size_t kDefaultWorkerCount = 4;
constexpr std::size_t kMaxWorkerCount = 16;

// Truncates `name` to the 16 byte limit of pthread_setname_np and applies it to the calling
// thread (Linux only, debugging aid for gdb/top -H).
void SetCurrentThreadName(const std::string& name)
{
#if defined(__linux__)
    if (pthread_setname_np(pthread_self(), name.substr(0, 15).c_str()) != 0) {
        // Best effort only: threading still works when the name cannot be set.
    }
#else
    static_cast<void>(name);
#endif
}

std::uint8_t* ToPointer(std::uint64_t addr)
{
    return reinterpret_cast<std::uint8_t*>(static_cast<std::uintptr_t>(addr));
}

// Parses a positive decimal size attribute (block count, worker count).
bool ParsePositiveCount(const std::string& text, std::size_t& value)
{
    const char* begin = text.data();
    const char* end = text.data() + text.size();
    std::uint64_t parsed = 0;
    const auto result = std::from_chars(begin, end, parsed);
    if (result.ec != std::errc{} || result.ptr != end || parsed == 0) { return false; }
    value = static_cast<std::size_t>(parsed);
    return true;
}

Status ResolveNsid(const std::string& kvns, std::uint32_t& nsid)
{
    if (kvns.empty()) {
        return Status::Error(StatusCode::INVALID_ARGUMENT, "IoOptions::kvns must not be empty");
    }
    nsid = KvNamespaceToNsid(kvns);
    return Status::OK();
}

Status ResolveBlockIdLow(const CacheKey& key, std::uint64_t& blockIdLow)
{
    const BinaryKey* binaryKey = key.TryGetBinaryKey();
    if (binaryKey == nullptr) {
        return Status::Error(StatusCode::INVALID_ARGUMENT,
                             "CacheKey must hold a BinaryKey to map to a libndskv block id");
    }
    blockIdLow = BinaryKeyToBlockIdLow(*binaryKey);
    return Status::OK();
}

// Entries of one block, in input order. A block with more than one entry is a segmented IO.
struct BlockGroup {
    std::uint64_t blockIdLow{0};
    std::vector<std::size_t> entryIndices;
};

Status GroupEntries(const std::vector<KVBuffer>& entries, std::vector<BlockGroup>& groups)
{
    groups.clear();
    std::unordered_map<std::uint64_t, std::size_t> groupIndexByBlock;
    for (std::size_t i = 0; i < entries.size(); ++i) {
        std::uint64_t blockIdLow = 0;
        Status status = ResolveBlockIdLow(entries[i].key, blockIdLow);
        if (!status.ok()) { return status; }
        if (entries[i].buffer.region.size == 0) {
            return Status::Error(StatusCode::INVALID_ARGUMENT,
                                 "entry " + std::to_string(i) + " has a zero-length buffer");
        }
        const auto inserted = groupIndexByBlock.emplace(blockIdLow, groups.size());
        if (inserted.second) { groups.push_back(BlockGroup{blockIdLow, {}}); }
        groups[inserted.first->second].entryIndices.push_back(i);
    }
    return Status::OK();
}

bool HasSegmentedBlock(const std::vector<BlockGroup>& groups)
{
    return std::any_of(groups.begin(), groups.end(),
                       [](const BlockGroup& group) { return group.entryIndices.size() > 1; });
}

// Arguments of NDS::batchGetSegs / NDS::batchPutSegs: per-block arrays plus the flattened
// per-segment arrays (segments of a block laid out from slot offset 0 in ascending offset).
struct SegmentedArgs {
    std::vector<std::uint64_t> blockIdLows;
    std::vector<std::uint16_t> blockIdHighs;
    std::vector<std::uint32_t> segCounts;
    std::vector<std::uint8_t*> segAddrs;
    std::vector<std::size_t> segLengths;
    std::vector<std::uint32_t> nsids;
};

// libndskv derives the slot offset of every segment from the length prefix sum, so the
// segments of a block have to start at slot offset 0 and cover it without gaps.
Status BuildSegmentedArgs(const std::vector<KVBuffer>& entries,
                          const std::vector<BlockGroup>& groups, std::uint32_t nsid,
                          SegmentedArgs& args)
{
    for (const auto& group : groups) {
        std::vector<std::size_t> ordered = group.entryIndices;
        std::sort(ordered.begin(), ordered.end(), [&entries](std::size_t lhs, std::size_t rhs) {
            return entries[lhs].offset < entries[rhs].offset;
        });

        std::size_t expectedOffset = 0;
        for (const std::size_t index : ordered) {
            const KVBuffer& entry = entries[index];
            if (entry.offset != expectedOffset) {
                return Status::Error(
                    StatusCode::INVALID_ARGUMENT,
                    "segments of a block must start at slot offset 0 and be contiguous: block " +
                        std::to_string(group.blockIdLow) + " has a segment at offset " +
                        std::to_string(entry.offset) + " but " +
                        std::to_string(expectedOffset) + " was expected");
            }
            args.segAddrs.push_back(ToPointer(entry.buffer.region.addr));
            args.segLengths.push_back(entry.buffer.region.size);
            expectedOffset += entry.buffer.region.size;
        }

        args.blockIdLows.push_back(group.blockIdLow);
        args.blockIdHighs.push_back(kBlockIdHigh);
        args.segCounts.push_back(static_cast<std::uint32_t>(ordered.size()));
        args.nsids.push_back(nsid);
    }
    return Status::OK();
}

// Two-dimensional (per block) arguments of NDS::batchGet / NDS::batchPut: one segment per
// block, addressed by the entry's own slot offset.
struct FlatArgs {
    std::vector<std::uint64_t> blockIdLows;
    std::vector<std::uint16_t> blockIdHighs;
    std::vector<std::uint8_t*> blockAddrs;
    std::vector<std::size_t> offsets;
    std::vector<std::size_t> lengths;
    std::vector<std::uint32_t> nsids;
};

void BuildFlatArgs(const std::vector<KVBuffer>& entries, std::uint32_t nsid, FlatArgs& args)
{
    for (const auto& entry : entries) {
        args.blockIdLows.push_back(BinaryKeyToBlockIdLow(*entry.key.TryGetBinaryKey()));
        args.blockIdHighs.push_back(kBlockIdHigh);
        args.blockAddrs.push_back(ToPointer(entry.buffer.region.addr));
        args.offsets.push_back(entry.offset);
        args.lengths.push_back(entry.buffer.region.size);
        args.nsids.push_back(nsid);
    }
}

// Maps a libndskv batch return code to a task result. libndskv reports how many blocks
// failed but not which ones, so a partially failed request cannot be attributed per entry:
// any failure fails the whole task (see the class comment in nds_kv_client.h).
TaskResult MakeBatchResult(std::size_t entryCount, std::int32_t returnCode, const char* operation)
{
    TaskResult result;
    if (returnCode == 0) {
        result.entryStatus.assign(entryCount, Status::OK());
        return result;
    }

    std::string message = std::string{"NDS::"} + operation;
    if (returnCode > 0) {
        message += " failed for " + std::to_string(returnCode) + " block(s) of " +
                   std::to_string(entryCount) + " entries";
    } else {
        message += " rejected the request (invalid arguments)";
    }
    result.status = Status::Error(StatusCode::IO_ERROR, message);
    result.entryStatus.assign(entryCount, Status::Error(StatusCode::IO_ERROR, message));
    return result;
}

// Runs the optional prerequisite on the worker thread, then the IO.
std::function<TaskResult()> MakeJob(std::function<Status()> prerequisite,
                                    std::function<TaskResult()> io)
{
    return [prerequisite = std::move(prerequisite), io = std::move(io)]() -> TaskResult {
        if (prerequisite) {
            Status status;
            try {
                status = prerequisite();
            } catch (const std::exception& error) {
                return TaskResult{Status::Error(StatusCode::INTERNAL_ERROR, error.what()), {},
                                  std::nullopt};
            } catch (...) {
                return TaskResult{Status::Error(StatusCode::INTERNAL_ERROR,
                                                "prerequisite threw an unknown exception"),
                                  {}, std::nullopt};
            }
            if (!status.ok()) { return TaskResult{status, {}, std::nullopt}; }
        }
        return io();
    };
}

}  // namespace

std::uint64_t BinaryKeyToBlockIdLow(const BinaryKey& key)
{
    std::uint64_t blockIdLow = 0;
    for (std::size_t i = 0; i < kCacheKeySizeBytes; ++i) {
        blockIdLow |= static_cast<std::uint64_t>(std::to_integer<std::uint8_t>(key[i])) << (8 * i);
    }
    return blockIdLow;
}

// ---------------------------------------------------------------------------------------
// Lifecycle
// ---------------------------------------------------------------------------------------

NDSKvClient::NDSKvClient() = default;

NDSKvClient::~NDSKvClient()
{
    // Shutdown() normally stopped the workers already; this covers clients that are destroyed
    // without it.
    StopWorkers();
}

void NDSKvClient::StartWorkers()
{
    {
        std::lock_guard<std::mutex> lock{queueMutex_};
        if (workersRunning_) { return; }
        workersRunning_ = true;
    }
    // Started from the method body rather than the constructor initializer list so that every
    // member a worker touches is constructed before it can run.
    workers_.reserve(workerCount_);
    for (std::size_t i = 0; i < workerCount_; ++i) {
        workers_.emplace_back(&NDSKvClient::WorkerLoop, this, i);
    }
}

void NDSKvClient::StopWorkers()
{
    std::vector<std::thread> workers;
    {
        std::lock_guard<std::mutex> lock{queueMutex_};
        if (!workersRunning_) { return; }
        // Clearing workersRunning_ under the queue lock makes a concurrent Enqueue() fail
        // instead of queueing a task that no worker would ever run.
        workersRunning_ = false;
        stop_ = true;
        workers = std::move(workers_);
        workers_.clear();
    }
    queueCv_.notify_all();
    // Every worker drains the tasks accepted before stop_ was set, then exits.
    for (auto& worker : workers) {
        if (worker.joinable()) { worker.join(); }
    }
}

Status NDSKvClient::Init(const KvClientConfig& config)
{
    std::lock_guard<std::mutex> lock{configMutex_};
    if (shutdown_.load()) {
        return Status::Error(StatusCode::NOT_INITIALIZED,
                             "this client has been shut down; create a new client instead");
    }
    if (registered_.load()) {
        return Status::Error(StatusCode::INVALID_ARGUMENT,
                             "Init() cannot reconfigure a client whose regions are registered");
    }

    const auto configPath = config.attrs.find(kConfigPathAttr);
    if (configPath == config.attrs.end() || configPath->second.empty()) {
        return Status::Error(StatusCode::INVALID_ARGUMENT,
                             std::string{"config attrs must contain a non-empty '"} +
                                 kConfigPathAttr + "'");
    }

    const auto blockCount = config.attrs.find(kBlockCountAttr);
    if (blockCount == config.attrs.end()) {
        return Status::Error(StatusCode::INVALID_ARGUMENT,
                             std::string{"config attrs must contain '"} + kBlockCountAttr + "'");
    }
    std::size_t parsedBlockCount = 0;
    if (!ParsePositiveCount(blockCount->second, parsedBlockCount)) {
        return Status::Error(StatusCode::INVALID_ARGUMENT,
                             std::string{"'"} + kBlockCountAttr +
                                 "' must be a positive integer, got '" + blockCount->second + "'");
    }

    std::size_t workerCount = kDefaultWorkerCount;
    const auto workerCountAttr = config.attrs.find(kWorkerCountAttr);
    if (workerCountAttr != config.attrs.end()) {
        if (!ParsePositiveCount(workerCountAttr->second, workerCount)) {
            return Status::Error(StatusCode::INVALID_ARGUMENT,
                                 std::string{"'"} + kWorkerCountAttr +
                                     "' must be a positive integer, got '" +
                                     workerCountAttr->second + "'");
        }
        workerCount = std::min(workerCount, kMaxWorkerCount);
    }

    ndsConfigPath_ = configPath->second;
    blockCount_ = parsedBlockCount;
    workerCount_ = workerCount;
    pendingRegions_.clear();
    defaultWaitTimeoutMs_ = config.defaultWaitTimeoutMs != 0 ? config.defaultWaitTimeoutMs
                                                             : kFallbackWaitTimeoutMs;
    initCalled_ = true;
    StartWorkers();
    return Status::OK();
}

Status NDSKvClient::Shutdown()
{
    // libndskv has no shutdown entry point: stop the workers after draining the tasks already
    // accepted. The client is terminal afterwards (Init() and IO fail with NOT_INITIALIZED),
    // but the results of drained tasks stay collectable through Wait().
    std::lock_guard<std::mutex> lock{configMutex_};
    shutdown_ = true;
    initCalled_ = false;
    StopWorkers();
    return Status::OK();
}

// ---------------------------------------------------------------------------------------
// Memory registration
// ---------------------------------------------------------------------------------------

Status NDSKvClient::RegisterRegions(const std::vector<MemoryRegion>& regions,
                                    std::vector<RegisteredMemory>& registeredRegions)
{
    registeredRegions.clear();
    std::lock_guard<std::mutex> lock{configMutex_};
    if (!initCalled_.load()) {
        return Status::Error(StatusCode::NOT_INITIALIZED, "Init() must be called before "
                                                          "RegisterRegions()");
    }
    if (registered_.load()) {
        return Status::Error(StatusCode::INVALID_ARGUMENT, "regions already registered");
    }

    for (const auto& region : regions) {
        if (region.addr == 0 || region.size == 0) {
            return Status::Error(StatusCode::INVALID_ARGUMENT,
                                 "RegisterRegions() rejects regions with a zero address or size");
        }
        pendingRegions_.push_back(region);
    }

    // libndskv registers memory only through init/initMulti, so the regions are accumulated
    // until the configured count is reached (more than requested is allowed and registered).
    if (pendingRegions_.size() < blockCount_) { return Status::OK(); }

    std::vector<void*> addresses;
    std::vector<std::uint64_t> lengths;
    addresses.reserve(pendingRegions_.size());
    lengths.reserve(pendingRegions_.size());
    for (const auto& region : pendingRegions_) {
        addresses.push_back(reinterpret_cast<void*>(static_cast<std::uintptr_t>(region.addr)));
        lengths.push_back(region.size);
    }

    const std::int32_t returnCode = NDS::initMulti(addresses, lengths, ndsConfigPath_.c_str());
    if (returnCode != 0) {
        // Drop the accumulated regions so the caller can retry with a fresh set.
        pendingRegions_.clear();
        return Status::Error(StatusCode::INTERNAL_ERROR,
                             "NDS::initMulti failed with code " + std::to_string(returnCode));
    }

    registeredRegions_.clear();
    registeredRegions_.reserve(pendingRegions_.size());
    for (std::size_t i = 0; i < pendingRegions_.size(); ++i) {
        RegisteredMemory registered;
        registered.region = pendingRegions_[i];
        registered.handle = static_cast<MRHandle>(i + 1);
        registered.tokenId = kRegisteredTokenId;
        registeredRegions_.push_back(registered);
    }
    pendingRegions_.clear();
    registered_ = true;
    registeredRegions = registeredRegions_;
    return Status::OK();
}

Status NDSKvClient::UnregisterRegions(const std::vector<MRHandle>& handles)
{
    // libndskv offers no unregister entry point; registration lives until the process ends.
    static_cast<void>(handles);
    return Status::OK();
}

// ---------------------------------------------------------------------------------------
// IO submission
// ---------------------------------------------------------------------------------------

Status NDSKvClient::QueryAsync(const std::vector<CacheKey>& keys, TaskId& taskId,
                               const IoOptions& options)
{
    taskId = kInvalidTaskId;
    Status ready = CheckIoReady();
    if (!ready.ok()) { return ready; }
    if (keys.empty()) {
        return Status::Error(StatusCode::INVALID_ARGUMENT, "QueryAsync() requires at least one key");
    }

    std::uint32_t nsid = 0;
    Status status = ResolveNsid(options.kvns, nsid);
    if (!status.ok()) { return status; }

    std::vector<std::uint64_t> blockIdLows;
    blockIdLows.reserve(keys.size());
    for (const auto& key : keys) {
        std::uint64_t blockIdLow = 0;
        status = ResolveBlockIdLow(key, blockIdLow);
        if (!status.ok()) { return status; }
        blockIdLows.push_back(blockIdLow);
    }
    const std::vector<std::uint16_t> blockIdHighs(blockIdLows.size(), kBlockIdHigh);

    auto io = [blockIdLows, blockIdHighs, nsid]() -> TaskResult {
        const std::int32_t returnCode = NDS::isExists(blockIdLows, blockIdHighs, nsid);
        TaskResult result;
        if (returnCode < 0) {
            const std::string message = "NDS::isExists rejected the request";
            result.status = Status::Error(StatusCode::IO_ERROR, message);
            result.entryStatus.assign(blockIdLows.size(),
                                      Status::Error(StatusCode::IO_ERROR, message));
            return result;
        }

        // isExists reports how many leading blocks of the request exist; everything from the
        // first miss on counts as absent.
        const std::size_t hits =
            std::min(static_cast<std::size_t>(returnCode), blockIdLows.size());
        QueryResult queryResult;
        queryResult.exists.resize(blockIdLows.size(), 0);
        queryResult.prefixHitKeys = static_cast<std::uint32_t>(hits);
        result.entryStatus.resize(blockIdLows.size());
        for (std::size_t i = 0; i < blockIdLows.size(); ++i) {
            const bool exists = i < hits;
            queryResult.exists[i] = exists ? 1 : 0;
            result.entryStatus[i] = Status{exists ? StatusCode::ENTRY_KEY_EXIST
                                                  : StatusCode::ENTRY_KEY_NOT_EXIST,
                                           {}};
        }
        result.queryResult = std::move(queryResult);
        return result;
    };

    return Enqueue(MakeJob(options.prerequisite, std::move(io)), taskId);
}

Status NDSKvClient::LoadAsync(const std::vector<KVBuffer>& entries, TaskId& taskId,
                              const IoOptions& options)
{
    taskId = kInvalidTaskId;
    Status ready = CheckIoReady();
    if (!ready.ok()) { return ready; }
    if (entries.empty()) {
        return Status::Error(StatusCode::INVALID_ARGUMENT,
                             "LoadAsync() requires at least one entry");
    }

    std::uint32_t nsid = 0;
    Status status = ResolveNsid(options.kvns, nsid);
    if (!status.ok()) { return status; }

    std::vector<BlockGroup> groups;
    status = GroupEntries(entries, groups);
    if (!status.ok()) { return status; }

    std::function<TaskResult()> io;
    if (!HasSegmentedBlock(groups)) {
        FlatArgs args;
        BuildFlatArgs(entries, nsid, args);
        io = [args = std::move(args), entryCount = entries.size()]() -> TaskResult {
            const std::int32_t returnCode =
                NDS::batchGet(args.blockIdLows, args.blockIdHighs, args.blockAddrs, args.offsets,
                              args.lengths, args.nsids);
            return MakeBatchResult(entryCount, returnCode, "batchGet");
        };
    } else {
        SegmentedArgs args;
        status = BuildSegmentedArgs(entries, groups, nsid, args);
        if (!status.ok()) { return status; }
        io = [args = std::move(args), entryCount = entries.size()]() -> TaskResult {
            const std::int32_t returnCode =
                NDS::batchGetSegs(args.blockIdLows, args.blockIdHighs, args.segCounts,
                                  args.segAddrs, args.segLengths, args.nsids);
            return MakeBatchResult(entryCount, returnCode, "batchGetSegs");
        };
    }

    return Enqueue(MakeJob(options.prerequisite, std::move(io)), taskId);
}

Status NDSKvClient::StoreAsync(const std::vector<KVBuffer>& entries, TaskId& taskId,
                               const IoOptions& options)
{
    taskId = kInvalidTaskId;
    Status ready = CheckIoReady();
    if (!ready.ok()) { return ready; }
    if (entries.empty()) {
        return Status::Error(StatusCode::INVALID_ARGUMENT,
                             "StoreAsync() requires at least one entry");
    }

    std::uint32_t nsid = 0;
    Status status = ResolveNsid(options.kvns, nsid);
    if (!status.ok()) { return status; }

    std::vector<BlockGroup> groups;
    status = GroupEntries(entries, groups);
    if (!status.ok()) { return status; }

    std::function<TaskResult()> io;
    if (!HasSegmentedBlock(groups)) {
        FlatArgs args;
        BuildFlatArgs(entries, nsid, args);
        io = [args = std::move(args), entryCount = entries.size()]() -> TaskResult {
            const std::int32_t returnCode =
                NDS::batchPut(args.blockIdLows, args.blockIdHighs, args.blockAddrs, args.offsets,
                              args.lengths, args.nsids);
            return MakeBatchResult(entryCount, returnCode, "batchPut");
        };
    } else {
        SegmentedArgs args;
        status = BuildSegmentedArgs(entries, groups, nsid, args);
        if (!status.ok()) { return status; }
        io = [args = std::move(args), entryCount = entries.size()]() -> TaskResult {
            const std::int32_t returnCode =
                NDS::batchPutSegs(args.blockIdLows, args.blockIdHighs, args.segCounts,
                                  args.segAddrs, args.segLengths, args.nsids);
            return MakeBatchResult(entryCount, returnCode, "batchPutSegs");
        };
    }

    return Enqueue(MakeJob(options.prerequisite, std::move(io)), taskId);
}

Status NDSKvClient::DeleteAsync(const std::vector<CacheKey>& keys, TaskId& taskId,
                                const IoOptions& options)
{
    taskId = kInvalidTaskId;
    if (!initCalled_.load()) {
        return Status::Error(StatusCode::NOT_INITIALIZED,
                             "Init() must be called before DeleteAsync()");
    }
    if (keys.empty()) {
        return Status::Error(StatusCode::INVALID_ARGUMENT,
                             "DeleteAsync() requires at least one key");
    }

    std::uint32_t nsid = 0;
    Status status = ResolveNsid(options.kvns, nsid);
    if (!status.ok()) { return status; }
    for (const auto& key : keys) {
        std::uint64_t blockIdLow = 0;
        status = ResolveBlockIdLow(key, blockIdLow);
        if (!status.ok()) { return status; }
    }

    // libndskv has no delete entry point: complete the task successfully without touching
    // storage (the keys keep their value).
    auto io = [entryCount = keys.size()]() -> TaskResult {
        TaskResult result;
        result.entryStatus.assign(entryCount, Status::OK());
        return result;
    };
    return Enqueue(MakeJob(options.prerequisite, std::move(io)), taskId);
}

// ---------------------------------------------------------------------------------------
// Task completion
// ---------------------------------------------------------------------------------------

bool NDSKvClient::Check(TaskId taskId)
{
    if (taskId == kInvalidTaskId) { return true; }

    std::shared_ptr<Task> task;
    {
        std::lock_guard<std::mutex> lock{taskMutex_};
        const auto iter = tasks_.find(taskId);
        if (iter == tasks_.end()) { return true; }  // unknown ids count as completed
        task = iter->second;
    }
    std::lock_guard<std::mutex> lock{task->mutex};
    return task->done;
}

Status NDSKvClient::Wait(TaskId taskId, std::uint64_t timeoutMs, TaskResult& result)
{
    result = TaskResult{};
    if (taskId == kInvalidTaskId) {
        result.status = Status::Error(StatusCode::TASK_NOT_FOUND, "unknown task id");
        return result.status;
    }

    std::shared_ptr<Task> task;
    {
        std::lock_guard<std::mutex> lock{taskMutex_};
        const auto iter = tasks_.find(taskId);
        if (iter == tasks_.end()) {
            result.status = Status::Error(StatusCode::TASK_NOT_FOUND, "unknown task id");
            return result.status;
        }
        task = iter->second;
    }

    const std::uint64_t effectiveTimeout =
        timeoutMs == 0 ? defaultWaitTimeoutMs_.load() : timeoutMs;
    bool completed = false;
    {
        std::unique_lock<std::mutex> lock{task->mutex};
        completed = task->cv.wait_for(lock, std::chrono::milliseconds{static_cast<long long>(effectiveTimeout)},
                                      [&task] { return task->done; });
        if (completed) { result = task->result; }
    }

    // The task is consumed even on timeout: the worker may still write into caller buffers,
    // so the result cannot be collected later.
    {
        std::lock_guard<std::mutex> lock{taskMutex_};
        tasks_.erase(taskId);
    }

    if (!completed) {
        result = TaskResult{};
        result.status = Status::Error(StatusCode::TIMEOUT, "Wait() timed out");
    }
    return result.status;
}

// ---------------------------------------------------------------------------------------
// Worker
// ---------------------------------------------------------------------------------------

Status NDSKvClient::CheckIoReady() const
{
    if (!initCalled_.load()) {
        return Status::Error(StatusCode::NOT_INITIALIZED, "Init() has not been called");
    }
    if (!registered_.load()) {
        return Status::Error(StatusCode::BUFFER_NOT_REGISTERED,
                             "RegisterRegions() has not collected enough regions yet, so "
                             "NDS::initMulti() has not been called");
    }
    return Status::OK();
}

Status NDSKvClient::Enqueue(std::function<TaskResult()> run, TaskId& taskId)
{
    auto task = std::make_shared<Task>();
    task->run = std::move(run);
    {
        std::lock_guard<std::mutex> lock{taskMutex_};
        task->id = nextTaskId_++;
        taskId = task->id;
        tasks_.emplace(task->id, task);
    }
    bool queued = false;
    {
        std::lock_guard<std::mutex> lock{queueMutex_};
        queued = workersRunning_;
        if (queued) { queue_.push_back(task); }
    }
    if (!queued) {
        // Shutdown() stopped the workers in the meantime: drop the task instead of queueing
        // it for workers that will never run it.
        std::lock_guard<std::mutex> lock{taskMutex_};
        tasks_.erase(task->id);
        taskId = kInvalidTaskId;
        return Status::Error(StatusCode::NOT_INITIALIZED,
                             "the worker is not running, the client cannot accept IO");
    }
    queueCv_.notify_one();
    return Status::OK();
}

void NDSKvClient::WorkerLoop(std::size_t index)
{
    SetCurrentThreadName("nds-worker-" + std::to_string(index));
    for (;;) {
        std::shared_ptr<Task> task;
        {
            std::unique_lock<std::mutex> lock{queueMutex_};
            // After StopWorkers() set stop_, the loop keeps draining the queue and only exits
            // once nothing is left (whichever worker gets a task runs it, so no task is
            // dropped as long as one worker is still draining).
            queueCv_.wait(lock, [this] { return stop_ || !queue_.empty(); });
            if (queue_.empty()) { return; }
            task = std::move(queue_.front());
            queue_.pop_front();
        }

        TaskResult result;
        try {
            result = task->run();
        } catch (const std::exception& error) {
            result = TaskResult{Status::Error(StatusCode::INTERNAL_ERROR, error.what()), {},
                                std::nullopt};
        } catch (...) {
            result = TaskResult{Status::Error(StatusCode::INTERNAL_ERROR,
                                              "task threw an unknown exception"),
                                {}, std::nullopt};
        }

        {
            std::lock_guard<std::mutex> lock{task->mutex};
            task->result = std::move(result);
            task->done = true;
        }
        task->cv.notify_all();
    }
}

std::unique_ptr<KvClient> CreateKvClient()
{
    return std::unique_ptr<KvClient>{new NDSKvClient()};
}

}  // namespace kv
