#pragma once

#include <cstdint>
#include <cstddef>

#define API_EXPORT __attribute__((visibility("default")))

#ifdef __cplusplus
#include <vector>

// 80-bit block_key（SDK block_key：key_low[7:0] + key_high[9:8]，共 10 字节）：
// 所有读写查接口的 key 以 (keyLow, keyHigh) 形式传递，keyHigh 为高 16 位。
// wrapper 默认对整个 80-bit key 做 xxhash 打散（conf key_scatter=0 可关闭），
// 使盘框分盘/分链均匀；读写查经同一变换，语义一致。
namespace NDS {
    API_EXPORT int32_t init(void *memAddr, uint64_t length, const char *path_nds_config = nullptr);

    API_EXPORT int32_t initMulti(std::vector<void*> memAddrs, std::vector<uint64_t> lengths, const char *path_nds_config = nullptr);

    API_EXPORT int32_t isExists(std::vector<uint64_t> blockIdLows, std::vector<uint16_t> blockIdHighs, uint32_t nsid = 0);

    API_EXPORT int32_t get(uint64_t blockIdLow, uint16_t blockIdHigh, uint8_t *blockAddr, size_t offset, size_t length, uint32_t nsid);

    API_EXPORT int32_t batchGet(std::vector<uint64_t> blockIdLows, std::vector<uint16_t> blockIdHighs, std::vector<uint8_t *> blockAddrs,
         std::vector<size_t> offsets, std::vector<size_t> lengths, std::vector<uint32_t> nsids);

    API_EXPORT int32_t put(uint64_t blockIdLow, uint16_t blockIdHigh, uint8_t *blockAddr, size_t offset, size_t length, uint32_t nsid);

    API_EXPORT int32_t batchPut(std::vector<uint64_t> blockIdLows, std::vector<uint16_t> blockIdHighs, std::vector<uint8_t *> blockAddrs,
         std::vector<size_t> offsets, std::vector<size_t> lengths, std::vector<uint32_t> nsids);

    // 多段批量读写（batchPutSegs/batchGetSegs）：一个 block（key）可携带多段
    // (blockAddr, length) 数据段，支持同一 block 的数据分散在多个不连续内存区间
    // （scatter/gather）。老 batchPut/batchGet 语义不变（等价于每 block 1 段）。
    // 数组布局：blockIdLows/blockIdHighs/nsids/segCounts 为 per-block（N 项）；
    // segAddrs/segLengths 为 per-segment 平铺数组（M = sum(segCounts) 项），
    // block i 的段位于下标 [prefix(i), prefix(i)+segCounts[i])（prefix 为前缀和）。
    // 各段 slot offset 不由调用方传入：按 segs 数组顺序从 offset 0 起无缝铺满，
    // 段 k 的 slot 起点 = 前面各段长度之和。
    // 读：各段总长不得超过 value_size；按 read_batch 对齐补读扩展后的各段 host
    //    区间不得互相重叠（并发 RDMA 写回重叠区间会竞争）。
    // 写：总长可小于 value_size（尾部自动按短写补齐语义写满 slot）；各段可
    //    分属不同 MR（addr_pair 携带按各段实际地址解析的 remote_key）。
    // 重复 (key, nsid) 的 block 条目会被拒绝：多区间需求应表达为同一 block 的
    // 多个 segment，而非重复 block 条目（重复条目会破坏 total_blocks 的 distinct
    // key 语义，写路径还存在同 slot 非单调覆盖写风险）。
    API_EXPORT int32_t batchGetSegs(std::vector<uint64_t> blockIdLows, std::vector<uint16_t> blockIdHighs,
         std::vector<uint32_t> segCounts, std::vector<uint8_t *> segAddrs,
         std::vector<size_t> segLengths, std::vector<uint32_t> nsids);

    API_EXPORT int32_t batchPutSegs(std::vector<uint64_t> blockIdLows, std::vector<uint16_t> blockIdHighs,
         std::vector<uint32_t> segCounts, std::vector<uint8_t *> segAddrs,
         std::vector<size_t> segLengths, std::vector<uint32_t> nsids);
}
#endif

extern "C" {
    API_EXPORT int32_t c_init(void *memAddr, uint64_t length, const char *path_nds_config);

    API_EXPORT int32_t c_init_multi(const void *const *memAddrs, const uint64_t *lengths, size_t count, const char *path_nds_config);

    API_EXPORT int32_t c_isExists(const uint64_t *blockIds, size_t count, uint32_t nsid);

    API_EXPORT int32_t c_get(uint64_t blockId, uint8_t *blockAddr, size_t offset, size_t length, uint32_t nsid);

    API_EXPORT int32_t c_batchGet(const uint64_t *blockIds, uint8_t **blockAddrs,
         const size_t *offsets, const size_t *lengths, const uint32_t *nsids, size_t count);

    API_EXPORT int32_t c_put(uint64_t blockId, uint8_t *blockAddr, size_t offset, size_t length, uint32_t nsid);

    API_EXPORT int32_t c_batchPut(const uint64_t *blockIds, uint8_t **blockAddrs,
         const size_t *offsets, const size_t *lengths, const uint32_t *nsids, size_t count);

    // 多段批量读写的 C ABI（仍为 64-bit key，key_high 恒 0）：
    // blockCount 为 block 数；blockIds/segCounts/nsids 长度为 blockCount，
    // segAddrs/segLengths 长度为 sum(segCounts)（按 block 顺序拼接平铺）；
    // 各段 slot offset 由长度前缀和从 0 推导（调用方不传 offset）。
    API_EXPORT int32_t c_batchGetSegs(const uint64_t *blockIds, size_t blockCount,
         const uint32_t *segCounts, uint8_t **segAddrs,
         const size_t *segLengths, const uint32_t *nsids);

    API_EXPORT int32_t c_batchPutSegs(const uint64_t *blockIds, size_t blockCount,
         const uint32_t *segCounts, uint8_t **segAddrs,
         const size_t *segLengths, const uint32_t *nsids);
}
