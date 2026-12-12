# 实现进度 / 交接说明

> 用途：NDSKvClient 开工前的上下文快照。新会话先读本文件 + `draft.md`（设计）+ `README.md`（构建/测试）。

## 一句话状态

库骨架、构建脚本、内存版 libndskv、26 个单元测试已就绪并提交；**`NDSKvClient` 与
`kv::CreateKvClient()` 尚未实现**（当前 `include/kv_client.h` 中唯一没有定义的符号）。

## 仓库与构建

- 路径：`~/dev/nds_kv_client`，分支 `main`，工作区干净
- 最近提交：`564890b update README.md` ← `eaa7f44 rename nds_kv interface target to nds_kv_backend`
  ← `244b19d add in-memory libndskv backend with unit tests` ← `113ccf0 ...`
- 工具链现状：cmake 3.31、g++ 14.2、系统 GoogleTest 1.15；**本机没有 `libndskv.so`**

```bash
# 构建 + 测试（默认内存版后端，26 个用例）
cmake -S . -B build -DWARNINGS_AS_ERRORS=ON && cmake --build build -j
cd build && ctest --output-on-failure

# 真实库后端
cmake -S . -B build-ext -DNDS_KV_BACKEND=external -DNDS_KV_LIB=/opt/nds/lib/libndskv.so
```

CMake 目标：`nds_kv_client`（SHARED，SDK 本体）、`nds_kv_memory`（SHARED，内存版 libndskv）、
`nds_kv_backend`（INTERFACE，选定的 libndskv 后端，`nds_kv_client` 与测试都链接它）。

选项：`NDS_KV_BACKEND`（memory 默认 / external）、`NDS_KV_LIB`、`NDS_KV_INCLUDE_DIR`
（默认 `third_party/ndskv`）、`BUILD_UNIT_TESTS`（默认 ON）、`WARNINGS_AS_ERRORS`。

## 已完成

### 1. `KvClientConfig::LoadFromFile`（`src/kv_client_config.cc`）

从上游 `kv_semantics/src/client/utils/config_utils.cc` 整体搬迁，**单文件自包含**：上游依赖的
`parser_common.*`、`status_utils.h`、`logger.h` 全部内联为匿名命名空间助手，本文件只依赖
`kv_types.h` + 标准库。

- 与上游行为逐字节等价（10 组定向用例 + 300 组 fuzz 差分验证过）
- 支持全部键族：`client.*`、`view.config_path`、`waitTimeoutMs`、`inference.engine`、
  `client.namespace_value_sizes`、`transport.*`（含 `transport.asuIds`）、`asuInfo.<id>`、
  以及 camelCase / snake_case 别名
- attrs 归一：`client.hashTable.*` / `client.*` → 无前缀键，如
  `client.contiguous_block_affinity.block_count` → `attrs["contiguous_block_affinity.block_count"]`
- 每次调用先 `config = KvClientConfig{}`（重置）
- ⚠️ 保留了上游行为：数值字段非法时 `std::stoull` **抛异常**（如 `transport.asuIds=abc`、
  `asuInfo.abc=...`），不是返回错误 Status

### 2. `kvns -> nsid`（`src/kv_namespace_hash.h/.cc`）

- `kv::KvNamespaceToNsid(const std::string&)` = `XXH32(kvns.data(), kvns.size(), 5381)`，
  常量 `kNamespaceHashSeed = 5381`；内部头（不在 `include/`，不 install）
- 已用真实环境两组 `(kvns, nsid)` 验证：`zero-vllm1`→3766547858、`zero-testtool`→3869419735
- `.cc` 内 `#ifndef XXH_INLINE_ALL / #define` 兜底，CMake 另以 PRIVATE 方式定义

### 3. 内存版 libndskv（`third_party/ndskv/memory/`）

只实现 `nds_interface.h` 的 **C++ 接口**（10 个 `NDS::*`），C 接口未实现（客户端用不到）。

语义对齐真实 wrapper（细节见该目录 `README.md`）：
- key = 完整 80-bit `(keyLow, keyHigh)`，按 `nsid` 分区
- 缓冲区必须落在 `init/initMulti` 注册区间内，否则返回错误
- 每个 block 是 `value_size` 字节 slot（默认 32 MiB，可由 `path_nds_config` 同目录的
  `nds_wrapper.conf` 的 `value_size_kb` / `value_size_mb` / `value_size_kb_nsid<N>` 覆盖）
- 短写合法，未写尾部读出为 0；读写均不得超出 slot（否则 -1）
- batch：并行数组长度必须一致；重复 `(nsid, key)` 拒绝；返回失败 block 数，参数非法 -1
- 多段：同一 block 各段从 slot offset 0 按长度前缀和铺开
- `isExists` 返回从头连续命中的 block 数
- 刻意差异：无 key 打散、无 4096 页对齐要求、无读写 batch/REQ 打包与异步 task、无读放大对齐
- 测试钩子（生产代码不得依赖）：`NDS::memory::Reset()/BlockCount()/ValueSize(nsid)`
- `NDS_MEM_VERBOSE=1` 时打印被拒调用与注册信息

### 4. 单元测试（26 个，全绿）

| 文件 | 数量 | 覆盖 |
| --- | --- | --- |
| `tests/kv_client_config_test.cc` | 4 | draft 配置进 attrs、别名归一、加载重置、缺文件 NOT_FOUND |
| `tests/kv_namespace_hash_test.cc` | 4 | seed、真实环境 kvns/nsid 对、参考值、稳定性 |
| `tests/nds_memory_test.cc` | 18 | put/get、offset、缺失块、短写、MR 越界、超 value_size、isExists 前缀、nsid 隔离、批量/多段、参数校验、value_size 配置解析、Reset |

约定：测试 fixture 注册一块 pool（8×4096），用 `Slot(i)`/`Stage(i, bytes)` 取已注册指针；
内存测试仅在 `NDS_KV_BACKEND=memory` 时参与构建；每个用例 `SetUp` 调 `NDS::memory::Reset()`。

### 5. 头文件可见性约定

- `include/` = 公共 API（`kv_client.h`、`kv_types.h`），参与 install，且不含任何第三方头
- `third_party/` = `ndskv/nds_interface.h`（vendor，与 `~/dev/pynds_kv/vllm/NDS_include/`
  逐字节一致）、`ndskv/memory/`、`xxhash/xxhash.h`；**均不 install**，仅库私有 include 路径

## 未完成：下一步就是 NDSKvClient

新增 `src/nds_kv_client.cc`（+ 如需内部头 `src/nds_kv_client.h`），实现
`include/kv_client.h` 的全部虚函数与 `kv::CreateKvClient()`，按 `draft.md`：

- `Init`：只保存 `attrs["view.config_path"]` 与 `attrs["contiguous_block_affinity.block_count"]`，
  不立即调 `initMulti`
- `RegisterRegions`：累积 addr/size，达到 `block_count`（可超过）时调 `NDS::initMulti`，
  出参 handle 从 1 递增、`tokenId=0`；未达标则返回 OK 继续等待
- `QueryAsync` → `NDS::isExists`；`LoadAsync` → `NDS::batchGet` 或 `batchGetSegs`
  （按 key 聚簇：单段走 batchGet，多段要求 offset 从 0 起连续）；`StoreAsync` 同理走 put；
  `DeleteAsync` 直接构造成功任务（libndskv 无删除接口）
- `Shutdown` / `UnregisterRegions`：空实现返回 OK
- 异步机制自定（建议：单 worker 线程 + task 表 + condition_variable，`Check` 不消费、
  `Wait` 消费且超时也消费，`timeoutMs==0` 用默认超时）
- `kvns` 用 `KvNamespaceToNsid` 转 nsid；`CacheKey` 必须持有 `BinaryKey` 才能转 blockId
- **待决策**：`BinaryKey(8×byte)` → `uint64_t keyLow` 的字节序（draft.md 明确留给实现者决定；
  内存后端不关心，但真机/跨机一致性上建议固定为小端并加测试钉死）

## 写代码前必读的约束/坑

1. **MR 约束（最容易踩）**：内存版与真实库都要求所有传给 `NDS::*` 的指针落在已注册区间。
   draft 的 Load/Store 直接透传 `entry.buffer.region.addr`，所以 `RegisterRegions` 收集到的
   region 必须全部注册；若实现里自建 staging buffer，也必须一并注册（或在 `block_count`
   门限之外额外注册）。
2. 内存版 `value_size` 默认 32 MiB：读写超界直接失败；短写尾部读 0。真机可能更小，
   测试里需要小 value_size 时用 `nds_wrapper.conf`（已有测试示例）。
3. `isExists` 是**前缀命中**语义：从第一个不存在的 key 起全部视为不存在。
4. batch 系列参数非法返回 `-1`，部分失败返回失败条数（>0），全成功返回 0。
5. 当前 `libnds_kv_client.so` 还没有任何 `NDS::*` 引用（`nm -D --undefined-only` 为空），
   所以 `NEEDED` 里没有 `libnds_kv_memory.so`；实现 NDSKvClient 后才会真正链接后端。
6. 真机语义参考（本机已有源码）：`~/dev/pynds_kv/vllm/NDS3.0/nds_wrapper.cpp`（wrapper 语义
   1:1 参考）、`nds_c_adapter.cpp`（C API 映射，本次不需要）。

## 已完成的设计决策（无需再讨论）

- `include/` 只放公共 API；第三方头（xxhash、nds_interface）下沉 `third_party/`，不安装、
  不进入下游 include 路径
- 后端选择用 `NDS_KV_BACKEND` + INTERFACE 目标 `nds_kv_backend`（配置期二选一，非运行时多态）；
  不加命名空间别名
- `LoadFromFile` 不做异常包装，保持上游行为
- `XXH_INLINE_ALL` 以 PRIVATE 提供，`include/xxhash.h` 不再对外暴露
