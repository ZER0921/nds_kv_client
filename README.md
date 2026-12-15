# nds_kv_client

基于 libndskv 实现的 `kv::KvClient`（接口见 `include/kv_client.h`）。设计说明见 `draft.md`。

## 目录结构

```
include/              # 仅公共 API，参与 install
  kv_client.h          KvClient 抽象接口与 CreateKvClient() 声明
  kv_types.h           配置、状态码、内存/任务等公共类型
src/                  # 内部实现，不 install
  kv_client_config.cc  KvClientConfig::LoadFromFile 实现
  kv_namespace_hash.h/.cc  kvns -> nsid 散列（XXH32, seed 5381）
  nds_kv_client.h/.cc  NDSKvClient（KvClient 的 libndskv 实现）与 CreateKvClient()
third_party/          # 第三方依赖（vendor 副本 / 单头库），仅库自身可见
  ndskv/nds_interface.h    libndskv 的 C/C++ 接口声明（NDS::* / c_*）
  ndskv/memory/            内存版 libndskv（仅实现 NDS::*，用于本地测试），另有 README
  xxhash/xxhash.h          xxHash v0.8.3
tests/
  kv_client_config_test.cc  KvClientConfig 单元测试
  kv_namespace_hash_test.cc kvns -> nsid 散列单元测试
  nds_memory_test.cc        内存版 libndskv 单元测试（仅 NDS_KV_BACKEND=memory 时构建）
  nds_kv_client_test.cc     NDSKvClient 单元测试（仅 NDS_KV_BACKEND=memory 时构建）
```

`include/` 只包含对外 API 契约，`third_party/` 下的第三方依赖不会被安装，也不进入下游的
include 路径（避免与下游自带的同名头冲突）。

## 环境要求

- CMake >= 3.18
- 支持 C++17 的编译器（GCC/Clang）
- 单元测试需要 GoogleTest（`find_package(GTest)`；Debian/Ubuntu：`apt install libgtest-dev`，源码包通常已随 CMake 配置一起安装）
- `libndskv.so` 仅在 `NDS_KV_BACKEND=external` 时需要；默认使用仓库内的内存版 libndskv，
  无需任何外部 NDS 库或部署环境

## 构建库

```bash
# 配置（Debug；库本身与测试默认一起构建）
cmake -S . -B build -DCMAKE_BUILD_TYPE=Debug

# 编译
cmake --build build -j
```

产物：`build/libnds_kv_client.so`。

只编库、不编测试：

```bash
cmake -S . -B build -DBUILD_UNIT_TESTS=OFF
cmake --build build -j
```

链接 `libndskv.so`（部署环境，后续 NDSKvClient 实现完成后需要）：

```bash
cmake -S . -B build -DNDS_KV_BACKEND=external -DNDS_KV_LIB=/path/to/libndskv.so
cmake --build build -j
```

如果要用部署环境自带的 `nds_interface.h`（而不是仓库内的 vendor 副本）：

```bash
cmake -S . -B build -DNDS_KV_BACKEND=external \
      -DNDS_KV_INCLUDE_DIR=/opt/nds/include -DNDS_KV_LIB=/opt/nds/lib/libndskv.so
```

### libndskv 后端选择

`NDS_KV_BACKEND` 决定 `nds_kv_client` 链接哪个 libndskv 实现：

| 取值 | 行为 | 适用场景 |
| --- | --- | --- |
| `memory`（默认） | 构建并链接 `third_party/ndskv/memory`（内存版实现） | 本地开发、单元测试，无需 NDS 部署 |
| `external` | 链接 `-DNDS_KV_LIB=` 指定的真实 `libndskv.so` | 真实环境部署/联调 |

两者导出同名 `NDS::*` 符号，不能同时链接。内存版的行为说明、`value_size` 配置方式与
测试辅助接口见 [`third_party/ndskv/memory/README.md`](third_party/ndskv/memory/README.md)。

## NDSKvClient 语义

`kv::CreateKvClient()` 返回 `NDSKvClient`（`NDSKvClient` 类在内部的
`src/nds_kv_client.h` 中，不参与 install）。它实现了 `include/kv_client.h`，行为与
`draft.md` 一致，以下是由 libndskv 接口能力决定、**调用方必须了解**的几点。

### 配置项

`KvClientConfig::attrs` 只用到两个键（其余配置字段被忽略，`defaultWaitTimeoutMs` 只用于
`Wait(timeoutMs == 0)`）：

| attrs 键 | 含义 |
| --- | --- |
| `view.config_path` | 传给 `NDS::initMulti` 的 `path_nds_config`（非空） |
| `contiguous_block_affinity.block_count` | 等待注册的内存段数量（正整数） |
| `worker_thread_num` | worker 线程数，默认 **4**，上限 **16**（超出按 16 处理） |

配置文件里对应 `client.worker_thread_num=4`（`client.` 前缀在解析时被去掉；注意这是本仓库
对上游 `config_utils.cc` 的唯一扩展，其余键与上游逐字节等价）。

缺键、空值或 `block_count` 不是正整数时 `Init()` 返回 `INVALID_ARGUMENT`；
`worker_thread_num` 不是正整数（含 `0`）时同样返回 `INVALID_ARGUMENT`。

### 生命周期与内存注册

- `Init()` 只保存上述两个参数，**不**调用 libndskv；`RegisterRegions()` 累积内存段，
  数量达到（可以超过）`block_count` 时才调用一次 `NDS::initMulti`，此时返回的
  `registeredRegions` 的 `handle` 从 1 递增、`tokenId` 恒为 0。未达门限时返回 `OK` 且
  `registeredRegions` 为空，等待后续调用。
- 所有传给 libndskv 的缓冲区地址都必须落在注册区间内，因此应当把**全部**业务缓冲区
  作为 region 交给 `RegisterRegions()`。
- `initMulti` 调用成功后再调 `RegisterRegions()` 返回 `INVALID_ARGUMENT`（`regions
  already registered`）；libndskv 没有动态注册接口，`initMulti` 失败时会丢弃已累积的
  region，便于重新提交。
- 数据接口的就绪状态：未调 `Init()` → `NOT_INITIALIZED`；已调 `Init()` 但
  `initMulti` 尚未成功 → `BUFFER_NOT_REGISTERED`（`DeleteAsync` 不访问存储，只需
  `Init()`）。
- worker 线程由 `Init()` 创建、由 `Shutdown()` 停止（构造/析构不直接管理线程，析构时
  若未 `Shutdown()` 会兜底停止）。`Shutdown()` 会先把已提交的任务执行完再 join，因此
  `Shutdown()` 返回时这些任务的结果仍可用 `Wait()` 取回。
- `Shutdown()` 是**终态**（libndskv 本身没有 shutdown 接口）：之后 `Init()`、
  `RegisterRegions()` 以及 `QueryAsync/LoadAsync/StoreAsync/DeleteAsync` 都返回
  `NOT_INITIALIZED`，需要继续使用请新建一个 client。`Shutdown()` 可重复调用。
- `UnregisterRegions()` 是空实现，返回 `OK`。

### 批量 IO 只区分“全部成功”和“失败”

`NDS::batchGet/batchPut/batchGetSegs/batchPutSegs` 只返回**失败的 block 个数**，不告诉
调用方是哪几个 block 失败。因此 `LoadAsync`/`StoreAsync` **不会**返回
`PARTIAL_FAILED`：

- 全部成功 → `result.status == OK`，`entryStatus` 全为 `OK`；
- 只要有 block 失败（含 libndskv 因参数非法返回 `-1`）→ `result.status == IO_ERROR`，
  且 `entryStatus` 中**每个** entry 都是 `IO_ERROR`。

需要精确的逐 key 结果时，请一个请求只放一个 key。

### 键、命名空间与多段

- `CacheKey` 必须持有 `BinaryKey`，否则提交时返回 `INVALID_ARGUMENT`（`DeleteAsync` 同样
  校验）。
- `BinaryKey` → `blockIdLow` 固定按**小端**转换（`key[0]` 是最低字节），与主机字节序无关；
  `blockIdHigh` 恒为 0。
- `IoOptions::kvns` 不能为空，其 `nsid = XXH32(kvns, seed=5381)`。
- 同一个 key 的多个 entry 视为该 block 的多个数据段：内部按 `offset` 升序排列后要求首段
  `offset == 0` 且各段连续（libndskv 的 segs 接口按长度前缀和从 slot offset 0 铺开），
  否则提交时返回 `INVALID_ARGUMENT`；此时整批走 `batchGetSegs`/`batchPutSegs`，否则走
  `batchGet`/`batchPut`（单段时 `entry.offset` 原样传给 libndskv）。注意“整批走 segs”
  的判定：只要有一个 key 是多段，**所有** key 的首段都必须是 `offset == 0`（只含一个
  entry 的 key 也一样，它的 `offset` 在 segs 路径下不会被使用）。
- `QueryAsync` 的 `prefixHitKeys` 即 `NDS::isExists` 的返回值（前缀命中数），`exists` 中
  从第一个缺失 key 起全为 0，`valueSizes` 恒为空（libndskv 不返回 value size）。
- `DeleteAsync` 只是提交一个立即成功的任务（libndskv 无删除接口，数据仍在）。
- 空 `keys`/`entries` 返回 `INVALID_ARGUMENT`。

### 异步任务

- 提交时在调用线程完成参数校验（失败同步返回，且不占用 taskId），随后进入共享任务队列，
  由 **worker 线程池**（默认 4 个，`Init()` 创建、`Shutdown()` 停止）并发执行 `NDS::*`
  同步调用。libndskv 只有“提交即等待”的接口，IO 重叠只能靠多线程，因此 worker 数就是
  客户端允许的最大 IO 并发度。
- **不保证任何跨任务顺序**：后提交的任务可能先执行、先完成，包括两个操作同一 key 的任务。
  需要 read-after-write 的场景请等待前一个任务的 `Wait()` 返回，而不要依赖提交顺序。
  `worker_thread_num=1` 时“恰好”按提交顺序执行，但这不属于契约。
- `IoOptions::prerequisite` 在 worker 上、IO 之前执行一次（四个接口都支持）：返回错误则
  任务以该 Status 结束且不做 IO，抛异常则记为 `INTERNAL_ERROR`。多个 worker 会**并发**
  调用 prerequisite，回调必须线程安全。
- 任务队列无界：`KvClientConfig::maxInflightTasks` 目前不生效，客户端不做背压，调用方需
  自行控制并发提交数量。
- `Check()` 不消费任务；已完成或未知 taskId 返回 `true`。`Wait()` 消费任务（超时也消费）
  `timeoutMs == 0` 使用 `KvClientConfig::defaultWaitTimeoutMs`（为 0 时回退到 100ms），
  超时返回 `TIMEOUT`，未知 taskId 返回 `TASK_NOT_FOUND`，返回值恒等于 `result.status`。

### 关键编译选项

使用的关键编译选项（已在 `CMakeLists.txt` 中设置）：

- `-std=c++17`
- `-DXXH_INLINE_ALL`：以 PRIVATE 方式作用于库自身（`src/kv_namespace_hash.cc` 内另有 `#ifndef` 兜底），不会泄漏给下游使用者；`third_party/xxhash/` 仅库的私有 include 路径
- `-Wall -Wextra`；加 `-DWARNINGS_AS_ERRORS=ON` 可升级为 `-Werror`

## 构建并运行单元测试

```bash
# 配置（BUILD_UNIT_TESTS 默认 ON）
cmake -S . -B build -DCMAKE_BUILD_TYPE=Debug

# 编译库 + 测试可执行文件
cmake --build build -j

# 运行全部用例（在 build 目录下执行）
cd build && ctest --output-on-failure
```

产物：`build/tests/nds_kv_client_test`。也可以直接运行指定用例：

```bash
./build/tests/nds_kv_client_test --gtest_filter='KvClientConfigTest.*'
```

从零开始并开启告警即错误：

```bash
rm -rf build
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release -DWARNINGS_AS_ERRORS=ON
cmake --build build -j
cd build && ctest --output-on-failure
```

## 安装（可选）

```bash
cmake --install build --prefix /usr/local
```

安装内容：`lib/libnds_kv_client.so`、`include/` 下的公共头文件（不含 `third_party/`，xxHash 属于内部实现细节）。

## CMake 选项

| 选项 | 默认值 | 说明 |
| --- | --- | --- |
| `BUILD_UNIT_TESTS` | `ON` | 是否构建 `tests/` 下的 GoogleTest 用例 |
| `WARNINGS_AS_ERRORS` | `OFF` | 是否把编译告警当作错误（`-Werror`） |
| `NDS_KV_LIB` | 空 | 真实 libndskv 动态库路径；仅 `NDS_KV_BACKEND=external` 时使用 |
| `NDS_KV_BACKEND` | `memory` | libndskv 后端：`memory`（仓库内内存版）或 `external`（`NDS_KV_LIB`） |
| `NDS_KV_INCLUDE_DIR` | `third_party/ndskv` | `nds_interface.h` 所在目录；指向部署 SDK 即可用配套头文件编译 |
| `CMAKE_BUILD_TYPE` | `RelWithDebInfo` | 未指定时的默认构建类型 |
