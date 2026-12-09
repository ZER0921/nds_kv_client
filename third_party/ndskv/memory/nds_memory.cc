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

// In-memory implementation of the libndskv C++ API (NDS::*), used to exercise NDSKvClient in
// local runs and unit tests without a real NDS deployment.
//
// Behaviour mirrors the libndskv wrapper where it is observable by a client:
//   * keys are the full 80-bit (key_low, key_high) pair, scoped by nsid;
//   * block addrs must fall inside a memory region registered by init/initMulti;
//   * a block is a slot of `value_size` bytes; offset/length address a range inside it;
//   * writes may be shorter than the slot (short write), reads may be shorter as well;
//   * batch entry arrays must have equal length and may not repeat a (nsid, key) block;
//   * segments of one block are laid out from slot offset 0 following the length prefix sum;
//   * isExists reports how many leading blocks of the request exist.
//
// Deliberate differences from the real library (they do not affect client logic):
//   * no key scatter (xxhash) - a disk-layout concern, keys are used verbatim;
//   * no page/4096 alignment requirement on registered memory;
//   * no read/write batching, REQ packing, or async task IDs - every call is synchronous;
//   * reads of bytes that were never written return zeroes instead of stale slot content.
//
// `value_size` defaults to 32 MiB like the real wrapper and can be overridden by an
// `nds_wrapper.conf` sitting next to the nds config path (value_size_kb, value_size_mb,
// value_size_kb_nsid<N>). Set NDS_MEM_VERBOSE=1 to log rejected calls to stderr.
#include <algorithm>
#include <cmath>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "nds_interface.h"
#include "nds_memory.h"

namespace {

constexpr std::size_t kDefaultValueSize = 32U * 1024U * 1024U;
constexpr const char* kWrapperConfigName = "nds_wrapper.conf";

bool VerboseEnabled()
{
    static const bool enabled = [] {
        const char* env = std::getenv("NDS_MEM_VERBOSE");
        return env != nullptr && std::atoi(env) != 0;
    }();
    return enabled;
}

void LogError(const char* format, ...)
{
    if (!VerboseEnabled()) { return; }
    std::va_list args;
    va_start(args, format);
    std::fputs("[nds_memory] ", stderr);
    std::vfprintf(stderr, format, args);
    std::fputc('\n', stderr);
    va_end(args);
}

void LogInfo(const char* format, ...)
{
    if (!VerboseEnabled()) { return; }
    std::va_list args;
    va_start(args, format);
    std::fputs("[nds_memory] ", stderr);
    std::vfprintf(stderr, format, args);
    std::fputc('\n', stderr);
    va_end(args);
}

struct BlockKey {
    std::uint32_t nsid{0};
    std::uint16_t keyHigh{0};
    std::uint64_t keyLow{0};

    bool operator==(const BlockKey& other) const
    {
        return nsid == other.nsid && keyHigh == other.keyHigh && keyLow == other.keyLow;
    }
};

struct BlockKeyHash {
    std::size_t operator()(const BlockKey& key) const
    {
        constexpr std::size_t kMix = 0x9e3779b97f4a7c15ULL;
        std::size_t hash = std::hash<std::uint64_t>{}(key.keyLow);
        hash ^= std::hash<std::uint32_t>{}(key.nsid) + kMix + (hash << 6) + (hash >> 2);
        hash ^= std::hash<std::uint16_t>{}(key.keyHigh) + kMix + (hash << 6) + (hash >> 2);
        return hash;
    }
};

struct MemoryRegionRange {
    std::uintptr_t base{0};
    std::size_t size{0};
};

struct State {
    std::mutex mutex;
    std::vector<MemoryRegionRange> regions;
    std::size_t valueSize{kDefaultValueSize};
    std::unordered_map<std::uint32_t, std::size_t> valueSizeByNsid;
    std::unordered_map<BlockKey, std::vector<std::uint8_t>, BlockKeyHash> blocks;
};

State& GetState()
{
    static State state;
    return state;
}

// ---------------------------------------------------------------------------------------
// Configuration (nds_wrapper.conf subset understood by this backend)
// ---------------------------------------------------------------------------------------

std::string Trim(const std::string& value)
{
    const auto begin = value.find_first_not_of(" \t\r\n");
    if (begin == std::string::npos) { return ""; }
    const auto end = value.find_last_not_of(" \t\r\n");
    return value.substr(begin, end - begin + 1);
}

bool ParseUnsigned(const std::string& text, std::uint64_t& out)
{
    if (text.empty() || text.find_first_not_of("0123456789") != std::string::npos) {
        return false;
    }
    try {
        out = std::stoull(text, nullptr, 10);
    } catch (const std::exception&) {
        return false;
    }
    return true;
}

bool ParseMegabytes(const std::string& text, double& out)
{
    if (text.empty()) { return false; }
    char* end = nullptr;
    out = std::strtod(text.c_str(), &end);
    return end != nullptr && *end == '\0' && std::isfinite(out) && out > 0.0;
}

std::string WrapperConfigPath(const char* ndsConfigPath)
{
    if (ndsConfigPath == nullptr || ndsConfigPath[0] == '\0') { return kWrapperConfigName; }
    const std::string configPath{ndsConfigPath};
    const auto slash = configPath.find_last_of("/\\");
    if (slash == std::string::npos) { return kWrapperConfigName; }
    return configPath.substr(0, slash + 1) + kWrapperConfigName;
}

// Called with the state lock held.
void LoadWrapperConfig(const char* ndsConfigPath)
{
    auto& state = GetState();
    const auto wrapperPath = WrapperConfigPath(ndsConfigPath);
    std::ifstream configFile{wrapperPath};
    if (!configFile.is_open()) {
        LogInfo("wrapper config not found at %s, using defaults", wrapperPath.c_str());
        return;
    }

    constexpr const char* kNsidPrefix = "value_size_kb_nsid";
    std::string line;
    while (std::getline(configFile, line)) {
        const auto comment = line.find('#');
        if (comment != std::string::npos) { line.erase(comment); }
        const auto pos = line.find('=');
        if (pos == std::string::npos) { continue; }

        const auto key = Trim(line.substr(0, pos));
        const auto value = Trim(line.substr(pos + 1));
        std::uint64_t bytes = 0;
        if (key == "value_size_kb") {
            std::uint64_t kb = 0;
            if (ParseUnsigned(value, kb) && kb > 0) {
                state.valueSize = static_cast<std::size_t>(kb) * 1024U;
            } else {
                LogError("invalid %s='%s', keeping value_size=%zu", key.c_str(), value.c_str(),
                         state.valueSize);
            }
        } else if (key == "value_size_mb") {
            double mb = 0.0;
            if (ParseMegabytes(value, mb)) {
                state.valueSize = static_cast<std::size_t>(mb * 1024.0 * 1024.0 + 0.5);
            } else {
                LogError("invalid %s='%s', keeping value_size=%zu", key.c_str(), value.c_str(),
                         state.valueSize);
            }
        } else if (key.rfind(kNsidPrefix, 0) == 0) {
            std::uint64_t nsid = 0;
            std::uint64_t kb = 0;
            if (ParseUnsigned(key.substr(std::strlen(kNsidPrefix)), nsid) &&
                ParseUnsigned(value, kb) && kb > 0) {
                state.valueSizeByNsid[static_cast<std::uint32_t>(nsid)] =
                    static_cast<std::size_t>(kb) * 1024U;
            } else {
                LogError("invalid %s='%s', ignoring", key.c_str(), value.c_str());
            }
        } else if (key == "value_size") {
            // Not a real nds_wrapper.conf key; accepted for convenience in tests.
            if (ParseUnsigned(value, bytes) && bytes > 0) {
                state.valueSize = static_cast<std::size_t>(bytes);
            }
        }
    }
}

// ---------------------------------------------------------------------------------------
// Lookup helpers (all require the state lock to be held)
// ---------------------------------------------------------------------------------------

std::size_t ValueSizeForNsid(std::uint32_t nsid)
{
    const auto& state = GetState();
    const auto iter = state.valueSizeByNsid.find(nsid);
    return iter == state.valueSizeByNsid.end() ? state.valueSize : iter->second;
}

bool SlotRangeValid(std::uint32_t nsid, std::size_t offset, std::size_t length)
{
    const auto valueSize = ValueSizeForNsid(nsid);
    // Subtraction form: a huge offset must not wrap around the addition check.
    return offset <= valueSize && length <= valueSize - offset;
}

bool RegisteredMemoryContains(const void* addr, std::size_t length)
{
    if (addr == nullptr) { return false; }
    const auto address = reinterpret_cast<std::uintptr_t>(addr);
    for (const auto& region : GetState().regions) {
        if (region.size < length) { continue; }
        if (address >= region.base && address - region.base <= region.size - length) {
            return true;
        }
    }
    return false;
}

void CopyOut(const std::vector<std::uint8_t>& value, std::uint8_t* destination,
             std::size_t offset, std::size_t length)
{
    if (offset >= value.size()) {
        std::memset(destination, 0, length);
        return;
    }
    const auto available = std::min(length, value.size() - offset);
    std::memcpy(destination, value.data() + offset, available);
    // Short writes leave the tail of the slot unset: expose zeroes to keep reads repeatable.
    std::memset(destination + available, 0, length - available);
}

void CopyIn(std::vector<std::uint8_t>& value, const std::uint8_t* source, std::size_t offset,
            std::size_t length)
{
    const auto end = offset + length;
    if (value.size() < end) { value.resize(end, 0); }
    std::memcpy(value.data() + offset, source, length);
}

// ---------------------------------------------------------------------------------------
// Argument validation shared by the batch entry points
// ---------------------------------------------------------------------------------------

bool ValidateBatchArguments(const std::vector<std::uint64_t>& blockIds,
                            const std::vector<std::uint16_t>& blockIdHighs,
                            const std::vector<std::uint8_t*>& blockAddrs,
                            const std::vector<std::size_t>& offsets,
                            const std::vector<std::size_t>& lengths,
                            const std::vector<std::uint32_t>& nsids)
{
    const auto count = blockIds.size();
    if (blockIdHighs.size() != count || blockAddrs.size() != count ||
        offsets.size() != count || lengths.size() != count || nsids.size() != count) {
        LogError("batch: input size mismatch, blocks=%zu, highs=%zu, addrs=%zu, offsets=%zu, "
                 "lengths=%zu, nsids=%zu",
                 count, blockIdHighs.size(), blockAddrs.size(), offsets.size(), lengths.size(),
                 nsids.size());
        return false;
    }

    std::unordered_set<BlockKey, BlockKeyHash> seen;
    seen.reserve(count);
    for (std::size_t i = 0; i < count; ++i) {
        const BlockKey key{nsids[i], blockIdHighs[i], blockIds[i]};
        if (!seen.insert(key).second) {
            LogError("batch: duplicate block, nsid=%u, key=(%u, %llu)", key.nsid, key.keyHigh,
                     static_cast<unsigned long long>(key.keyLow));
            return false;
        }
        if (lengths[i] == 0) {
            LogError("batch: invalid io size, block index %zu length is zero", i);
            return false;
        }
        if (!SlotRangeValid(nsids[i], offsets[i], lengths[i])) {
            LogError("batch: range outside value size, nsid=%u, offset=%zu, length=%zu",
                     nsids[i], offsets[i], lengths[i]);
            return false;
        }
        if (!RegisteredMemoryContains(blockAddrs[i], lengths[i])) {
            LogError("batch: buffer not in any registered memory region, block index %zu", i);
            return false;
        }
    }
    return true;
}

bool ValidateSegArguments(const std::vector<std::uint64_t>& blockIdLows,
                          const std::vector<std::uint16_t>& blockIdHighs,
                          const std::vector<std::uint32_t>& segCounts,
                          const std::vector<std::uint8_t*>& segAddrs,
                          const std::vector<std::size_t>& segLengths,
                          const std::vector<std::uint32_t>& nsids)
{
    const auto blockCount = blockIdLows.size();
    if (blockIdHighs.size() != blockCount || segCounts.size() != blockCount ||
        nsids.size() != blockCount) {
        LogError("batchSegs: per-block size mismatch, blocks=%zu, highs=%zu, segCounts=%zu, "
                 "nsids=%zu",
                 blockCount, blockIdHighs.size(), segCounts.size(), nsids.size());
        return false;
    }

    std::size_t totalSegs = 0;
    for (std::size_t i = 0; i < blockCount; ++i) {
        if (segCounts[i] == 0) {
            LogError("batchSegs: block index %zu has zero segments", i);
            return false;
        }
        totalSegs += segCounts[i];
    }
    if (segAddrs.size() != totalSegs || segLengths.size() != totalSegs) {
        LogError("batchSegs: per-segment size mismatch, sum(segCounts)=%zu, addrs=%zu, "
                 "lengths=%zu",
                 totalSegs, segAddrs.size(), segLengths.size());
        return false;
    }

    std::unordered_set<BlockKey, BlockKeyHash> seen;
    seen.reserve(blockCount);
    std::size_t segBase = 0;
    for (std::size_t i = 0; i < blockCount; ++i) {
        const BlockKey key{nsids[i], blockIdHighs[i], blockIdLows[i]};
        if (!seen.insert(key).second) {
            LogError("batchSegs: duplicate block, nsid=%u, key=(%u, %llu)", key.nsid,
                     key.keyHigh, static_cast<unsigned long long>(key.keyLow));
            return false;
        }
        std::size_t slotOffset = 0;
        for (std::size_t k = 0; k < segCounts[i]; ++k, ++segBase) {
            if (segLengths[segBase] == 0) {
                LogError("batchSegs: block index %zu segment %zu has zero length", i, k);
                return false;
            }
            if (!SlotRangeValid(nsids[i], slotOffset, segLengths[segBase])) {
                LogError("batchSegs: block index %zu segments overflow value size %zu", i,
                         ValueSizeForNsid(nsids[i]));
                return false;
            }
            if (!RegisteredMemoryContains(segAddrs[segBase], segLengths[segBase])) {
                LogError("batchSegs: block index %zu segment %zu buffer not registered", i, k);
                return false;
            }
            slotOffset += segLengths[segBase];
        }
    }
    return true;
}

}  // namespace

// ---------------------------------------------------------------------------------------
// libndskv C++ API
// ---------------------------------------------------------------------------------------

int32_t NDS::initMulti(std::vector<void*> memAddrs, std::vector<uint64_t> lengths,
                       const char* path_nds_config)
{
    if (memAddrs.empty()) {
        LogError("initMulti: memAddrs is empty");
        return -1;
    }
    if (memAddrs.size() != lengths.size()) {
        LogError("initMulti: memAddrs/lengths size mismatch, addrs=%zu, lengths=%zu",
                 memAddrs.size(), lengths.size());
        return -1;
    }
    for (std::size_t i = 0; i < memAddrs.size(); ++i) {
        if (memAddrs[i] == nullptr || lengths[i] == 0) {
            LogError("initMulti: invalid region at index %zu", i);
            return -1;
        }
    }

    std::lock_guard<std::mutex> lock{GetState().mutex};
    auto& state = GetState();
    state.regions.clear();
    state.regions.reserve(memAddrs.size());
    for (std::size_t i = 0; i < memAddrs.size(); ++i) {
        state.regions.push_back(MemoryRegionRange{reinterpret_cast<std::uintptr_t>(memAddrs[i]),
                                                 static_cast<std::size_t>(lengths[i])});
        LogInfo("registered region[%zu]=[%p,+%llu)", i, memAddrs[i],
                static_cast<unsigned long long>(lengths[i]));
    }
    LoadWrapperConfig(path_nds_config);
    LogInfo("init done: regions=%zu, value_size=%zu", state.regions.size(), state.valueSize);
    return 0;
}

int32_t NDS::init(void* memAddr, uint64_t length, const char* path_nds_config)
{
    return NDS::initMulti({memAddr}, {length}, path_nds_config);
}

int32_t NDS::isExists(std::vector<uint64_t> blockIdLows, std::vector<uint16_t> blockIdHighs,
                      uint32_t nsid)
{
    if (blockIdLows.size() != blockIdHighs.size()) {
        LogError("isExists: blockIdLows/blockIdHighs size mismatch, %zu vs %zu",
                 blockIdLows.size(), blockIdHighs.size());
        return -1;
    }

    std::lock_guard<std::mutex> lock{GetState().mutex};
    const auto& blocks = GetState().blocks;
    int32_t hits = 0;
    for (std::size_t i = 0; i < blockIdLows.size(); ++i) {
        if (blocks.find(BlockKey{nsid, blockIdHighs[i], blockIdLows[i]}) == blocks.end()) {
            break;
        }
        ++hits;
    }
    return hits;
}

int32_t NDS::get(uint64_t blockId, uint16_t blockIdHigh, uint8_t* blockAddr, size_t offset,
                 size_t length, uint32_t nsid)
{
    if (blockAddr == nullptr || length == 0) {
        LogError("get: invalid arguments, blockId=%llu, length=%zu",
                 static_cast<unsigned long long>(blockId), length);
        return -1;
    }

    std::lock_guard<std::mutex> lock{GetState().mutex};
    if (!SlotRangeValid(nsid, offset, length)) {
        LogError("get: range outside value size, nsid=%u, offset=%zu, length=%zu", nsid, offset,
                 length);
        return -1;
    }
    if (!RegisteredMemoryContains(blockAddr, length)) {
        LogError("get: buffer not in any registered memory region, blockId=%llu",
                 static_cast<unsigned long long>(blockId));
        return -1;
    }
    const BlockKey key{nsid, blockIdHigh, blockId};
    const auto& blocks = GetState().blocks;
    const auto iter = blocks.find(key);
    if (iter == blocks.end()) {
        LogError("get: block not found, nsid=%u, key=(%u, %llu)", key.nsid, key.keyHigh,
                 static_cast<unsigned long long>(key.keyLow));
        return -1;
    }
    CopyOut(iter->second, blockAddr, offset, length);
    return 0;
}

int32_t NDS::put(uint64_t blockId, uint16_t blockIdHigh, uint8_t* blockAddr, size_t offset,
                 size_t length, uint32_t nsid)
{
    if (blockAddr == nullptr || length == 0) {
        LogError("put: invalid arguments, blockId=%llu, length=%zu",
                 static_cast<unsigned long long>(blockId), length);
        return -1;
    }

    std::lock_guard<std::mutex> lock{GetState().mutex};
    if (!SlotRangeValid(nsid, offset, length)) {
        LogError("put: range outside value size, nsid=%u, offset=%zu, length=%zu", nsid, offset,
                 length);
        return -1;
    }
    if (!RegisteredMemoryContains(blockAddr, length)) {
        LogError("put: buffer not in any registered memory region, blockId=%llu",
                 static_cast<unsigned long long>(blockId));
        return -1;
    }
    CopyIn(GetState().blocks[BlockKey{nsid, blockIdHigh, blockId}], blockAddr, offset, length);
    return 0;
}

int32_t NDS::batchGet(std::vector<uint64_t> blockIds, std::vector<uint16_t> blockIdHighs,
                      std::vector<uint8_t*> blockAddrs, std::vector<size_t> offsets,
                      std::vector<size_t> lengths, std::vector<uint32_t> nsids)
{
    if (blockIds.empty()) { return 0; }

    std::lock_guard<std::mutex> lock{GetState().mutex};
    if (!ValidateBatchArguments(blockIds, blockIdHighs, blockAddrs, offsets, lengths, nsids)) {
        return -1;
    }

    const auto& blocks = GetState().blocks;
    int32_t failures = 0;
    for (std::size_t i = 0; i < blockIds.size(); ++i) {
        const BlockKey key{nsids[i], blockIdHighs[i], blockIds[i]};
        const auto iter = blocks.find(key);
        if (iter == blocks.end()) {
            LogError("batchGet: block not found, nsid=%u, key=(%u, %llu)", key.nsid, key.keyHigh,
                     static_cast<unsigned long long>(key.keyLow));
            ++failures;
            continue;
        }
        CopyOut(iter->second, blockAddrs[i], offsets[i], lengths[i]);
    }
    return failures;
}

int32_t NDS::batchPut(std::vector<uint64_t> blockIds, std::vector<uint16_t> blockIdHighs,
                      std::vector<uint8_t*> blockAddrs, std::vector<size_t> offsets,
                      std::vector<size_t> lengths, std::vector<uint32_t> nsids)
{
    if (blockIds.empty()) { return 0; }

    std::lock_guard<std::mutex> lock{GetState().mutex};
    if (!ValidateBatchArguments(blockIds, blockIdHighs, blockAddrs, offsets, lengths, nsids)) {
        return -1;
    }

    for (std::size_t i = 0; i < blockIds.size(); ++i) {
        CopyIn(GetState().blocks[BlockKey{nsids[i], blockIdHighs[i], blockIds[i]}],
               blockAddrs[i], offsets[i], lengths[i]);
    }
    return 0;
}

int32_t NDS::batchGetSegs(std::vector<uint64_t> blockIdLows,
                          std::vector<uint16_t> blockIdHighs,
                          std::vector<uint32_t> segCounts,
                          std::vector<uint8_t*> segAddrs,
                          std::vector<size_t> segLengths,
                          std::vector<uint32_t> nsids)
{
    if (blockIdLows.empty()) { return 0; }

    std::lock_guard<std::mutex> lock{GetState().mutex};
    if (!ValidateSegArguments(blockIdLows, blockIdHighs, segCounts, segAddrs, segLengths,
                              nsids)) {
        return -1;
    }

    const auto& blocks = GetState().blocks;
    int32_t failures = 0;
    std::size_t segBase = 0;
    for (std::size_t i = 0; i < blockIdLows.size(); ++i) {
        const BlockKey key{nsids[i], blockIdHighs[i], blockIdLows[i]};
        const auto iter = blocks.find(key);
        if (iter == blocks.end()) {
            // A block read is atomic: a missing block fails without touching any segment.
            LogError("batchGetSegs: block not found, nsid=%u, key=(%u, %llu)", key.nsid,
                     key.keyHigh, static_cast<unsigned long long>(key.keyLow));
            ++failures;
            segBase += segCounts[i];
            continue;
        }
        std::size_t slotOffset = 0;
        for (std::size_t k = 0; k < segCounts[i]; ++k, ++segBase) {
            CopyOut(iter->second, segAddrs[segBase], slotOffset, segLengths[segBase]);
            slotOffset += segLengths[segBase];
        }
    }
    return failures;
}

int32_t NDS::batchPutSegs(std::vector<uint64_t> blockIdLows,
                          std::vector<uint16_t> blockIdHighs,
                          std::vector<uint32_t> segCounts,
                          std::vector<uint8_t*> segAddrs,
                          std::vector<size_t> segLengths,
                          std::vector<uint32_t> nsids)
{
    if (blockIdLows.empty()) { return 0; }

    std::lock_guard<std::mutex> lock{GetState().mutex};
    if (!ValidateSegArguments(blockIdLows, blockIdHighs, segCounts, segAddrs, segLengths,
                              nsids)) {
        return -1;
    }

    std::size_t segBase = 0;
    for (std::size_t i = 0; i < blockIdLows.size(); ++i) {
        auto& value = GetState().blocks[BlockKey{nsids[i], blockIdHighs[i], blockIdLows[i]}];
        std::size_t slotOffset = 0;
        for (std::size_t k = 0; k < segCounts[i]; ++k, ++segBase) {
            CopyIn(value, segAddrs[segBase], slotOffset, segLengths[segBase]);
            slotOffset += segLengths[segBase];
        }
    }
    return 0;
}

// ---------------------------------------------------------------------------------------
// Test-only extensions
// ---------------------------------------------------------------------------------------

void NDS::memory::Reset()
{
    std::lock_guard<std::mutex> lock{GetState().mutex};
    auto& state = GetState();
    state.regions.clear();
    state.blocks.clear();
    state.valueSizeByNsid.clear();
    state.valueSize = kDefaultValueSize;
}

std::size_t NDS::memory::BlockCount()
{
    std::lock_guard<std::mutex> lock{GetState().mutex};
    return GetState().blocks.size();
}

std::size_t NDS::memory::ValueSize(std::uint32_t nsid)
{
    std::lock_guard<std::mutex> lock{GetState().mutex};
    return ValueSizeForNsid(nsid);
}
