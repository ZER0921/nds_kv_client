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
#pragma once

#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include "kv_client.h"
#include "kv_types.h"

namespace kv {

// Converts an 8-byte BinaryKey into the libndskv `blockIdLow` argument.
//
// The mapping is little endian on every host: key[0] is the least significant byte. It is
// spelled out with shifts instead of a memcpy so that a key maps to the same libndskv block
// regardless of the byte order of the machine that encodes or decodes it.
std::uint64_t BinaryKeyToBlockIdLow(const BinaryKey& key);

// KvClient implementation backed by libndskv (NDS::* in nds_interface.h).
//
// Behaviour that callers must be aware of (see README.md, "NDSKvClient 语义"):
//
// * Memory regions: libndskv has no standalone region-registration call, so the regions are
//   handed to NDS::initMulti() from RegisterRegions(). Init() only records the configuration
//   and the number of regions to wait for (`contiguous_block_affinity.block_count`); until
//   enough regions have been collected, IO fails with BUFFER_NOT_REGISTERED (not
//   NOT_INITIALIZED: Init() *was* called, the client is simply still waiting for regions).
//   Once the regions are registered, further RegisterRegions() calls fail with
//   INVALID_ARGUMENT("regions already registered").
//
// * Partial IO failures: NDS::batchGet/batchPut/batchGetSegs/batchPutSegs only report how
//   many blocks failed, never which ones. LoadAsync and StoreAsync therefore never report
//   PARTIAL_FAILED: if any block of the request failed, the whole task fails with IO_ERROR
//   and every entry status is IO_ERROR. Callers that need per-key outcomes must submit one
//   request per key. A batch parameter error reported by libndskv (-1) is treated the same
//   way.
//
// * No delete / shutdown / unregister support in libndskv: DeleteAsync submits a task that
//   succeeds without touching storage (keys are still validated), Shutdown() only waits for
//   tasks already accepted, UnregisterRegions() is a no-op.
//
// * Asynchronous execution: submissions are validated on the calling thread and then queued
//   to a pool of workers (default 4, configurable through the `worker_thread_num` attr, at
//   most 16). libndskv offers no submit/wait split, so overlapping IO requires several
//   threads; every worker also runs IoOptions::prerequisite before the IO itself, which means
//   prerequisites may run concurrently and must be thread-safe.
//   The workers are created by Init() and stopped (after draining every accepted task) by
//   Shutdown(); the destructor stops them as well if Shutdown() was never called.
//
//   NO ORDERING IS GUARANTEED between tasks: a task submitted later may run - and complete -
//   before an earlier one, including two tasks that touch the same key. Callers that need
//   read-after-write have to observe the completion of the earlier task (Wait) instead of
//   relying on submission order. A single worker (`worker_thread_num=1`) happens to run the
//   tasks in submission order, but that is not part of the contract.
//
// * Shutdown() is terminal: it stops the worker, so afterwards Init() and every IO call fail
//   with NOT_INITIALIZED. Tasks accepted before Shutdown() are finished, and their results
//   remain collectable through Wait().
class NDSKvClient final : public KvClient {
public:
    NDSKvClient();
    ~NDSKvClient() override;

    NDSKvClient(const NDSKvClient&) = delete;
    NDSKvClient& operator=(const NDSKvClient&) = delete;

    Status Init(const KvClientConfig& config) override;
    Status Shutdown() override;

    Status QueryAsync(const std::vector<CacheKey>& keys, TaskId& taskId,
                      const IoOptions& options = {}) override;
    Status LoadAsync(const std::vector<KVBuffer>& entries, TaskId& taskId,
                     const IoOptions& options = {}) override;
    Status StoreAsync(const std::vector<KVBuffer>& entries, TaskId& taskId,
                      const IoOptions& options = {}) override;
    Status DeleteAsync(const std::vector<CacheKey>& keys, TaskId& taskId,
                       const IoOptions& options = {}) override;

    bool Check(TaskId taskId) override;
    Status Wait(TaskId taskId, std::uint64_t timeoutMs, TaskResult& result) override;

    Status RegisterRegions(const std::vector<MemoryRegion>& regions,
                           std::vector<RegisteredMemory>& registeredRegions) override;
    Status UnregisterRegions(const std::vector<MRHandle>& handles) override;

private:
    struct Task {
        TaskId id{kInvalidTaskId};
        std::function<TaskResult()> run;
        std::mutex mutex;
        std::condition_variable cv;
        bool done{false};
        TaskResult result;
    };

    void WorkerLoop(std::size_t index);
    // Starts/stops the worker pool; both are idempotent. Shutdown() stops the workers after
    // they drained the tasks accepted so far.
    void StartWorkers();
    void StopWorkers();
    // Registers a task in the task table and hands it to the worker.
    Status Enqueue(std::function<TaskResult()> run, TaskId& taskId);
    // NOT_INITIALIZED before Init(), BUFFER_NOT_REGISTERED until initMulti() succeeded.
    Status CheckIoReady() const;

    // --- async machinery -------------------------------------------------------------
    // One shared queue drained by `workerCount_` workers, so tasks run concurrently and in no
    // particular order (see the class comment).
    std::vector<std::thread> workers_;
    std::mutex queueMutex_;
    std::condition_variable queueCv_;
    std::deque<std::shared_ptr<Task>> queue_;
    // Both flags are guarded by queueMutex_. `workersRunning_` is false before Init() and
    // after Shutdown(), so no task can be queued without a worker to run it.
    bool workersRunning_{false};
    bool stop_{false};

    std::mutex taskMutex_;
    std::unordered_map<TaskId, std::shared_ptr<Task>> tasks_;
    TaskId nextTaskId_{1};

    // --- configuration captured by Init() / RegisterRegions() -------------------------
    std::mutex configMutex_;
    std::string ndsConfigPath_;
    std::size_t blockCount_{0};
    std::size_t workerCount_{0};
    std::vector<MemoryRegion> pendingRegions_;
    std::vector<RegisteredMemory> registeredRegions_;
    std::atomic<bool> initCalled_{false};
    std::atomic<bool> registered_{false};
    std::atomic<bool> shutdown_{false};
    std::atomic<std::uint64_t> defaultWaitTimeoutMs_{0};
};

}  // namespace kv
