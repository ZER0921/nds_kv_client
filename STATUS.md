# 实现进度 / 交接说明

> 用途：NDSKvClient 的上下文快照。新会话先读本文件 + `draft.md`（设计）+ `README.md`（构建/测试/语义）。

## 一句话状态

库骨架、构建脚本、内存版 libndskv、`NDSKvClient` + `kv::CreateKvClient()` 均已实现并提交，
`include/kv_client.h` 中所有符号都有定义；**79 个单元测试全绿**（client 52 + memory 18 +
config 5 + hash 4），另通过 TSan / ASan+UBSan+LSan 全量验证。

## 仓库与构建

- 路径：`~/dev/nds_kv_client`，分支 `main`
- 工具链：cmake 3.31、g++ 14.2、系统 GoogleTest 1.15；**本机没有 `libndskv.so`**

```bash
# 构建 + 测试（默认内存版后端）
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

从上游 `kv_semantics/src/client/utils/config_utils.cc` 整体搬迁，单文件自包含，与上游行为
逐字节等价（10 组定向用例 + 300 组 fuzz 差分验证过）。支持 `client.*`、`view.config_path`、
`waitTimeoutMs`、`inference.engine`、`client.namespace_value_sizes`、`transport.*`、
`asuInfo.<id>` 及 camelCase/snake_case 别名；attrs 归一去掉 `client.` 前缀。
⚠️ 保留上游行为：数值字段非法时 `std::stoull` 抛异常，不是返回错误 Status。

### 2. `kvns -> nsid`（`src/kv_namespace_hash.h/.cc`）

`XXH32(kvns.data(), kvns.size(), 5381)`；内部头不 install。已用真实环境两组
`(kvns, nsid)` 验证。

### 3. 内存版 libndskv（`third_party/ndskv/memory/`）

只实现 `nds_interface.h` 的 10 个 `NDS::*` C++ 接口，语义对齐真实 wrapper（key 为完整
80-bit、按 nsid 分区、缓冲区必须在注册区间内、slot = `value_size`、短写、批量参数校验、
多段按长度前缀和铺开、`isExists` 前缀命中）。刻意省略 key 打散、页对齐、REQ 打包、异步 task。
测试钩子 `NDS::memory::Reset()/BlockCount()/ValueSize(nsid)`；`NDS_MEM_VERBOSE=1` 打印被拒调用。

### 4. `NDSKvClient`（`src/nds_kv_client.h/.cc`）

`NDSKvClient` 实现 `kv::KvClient` 全部虚函数，`kv::CreateKvClient()` 返回它。要点：

- `Init`：只保存 `attrs["view.config_path"]` 与 `attrs["contiguous_block_affinity.block_count"]`
  （缺失/空/非正整数 → `INVALID_ARGUMENT`），不调 libndskv
- `RegisterRegions`：累积 region，数量 `>= block_count` 时调一次 `NDS::initMulti`，
  handle 从 1 递增、`tokenId=0`；未达门限 → `OK` + 空列表；成功后再调用 →
  `INVALID_ARGUMENT("regions already registered")`；`initMulti` 失败 → `INTERNAL_ERROR`
  并丢弃已累积 region
- 就绪状态：未 `Init` → `NOT_INITIALIZED`；`Init` 过但 `initMulti` 未成功 →
  `BUFFER_NOT_REGISTERED`（`DeleteAsync` 不访问存储，只需 `Init`）
- `QueryAsync` → `NDS::isExists`（`prefixHitKeys` = 返回值，`exists` 从首个 miss 起为 0，
  `valueSizes` 恒空，`entryStatus` 用 `ENTRY_KEY_EXIST/ENTRY_KEY_NOT_EXIST`）
- `LoadAsync`/`StoreAsync` → 按 key 聚簇（保持首次出现顺序）：全单段走 `batchGet/batchPut`
  （`offset` 原样透传），存在多段则整批走 `batchGetSegs/batchPutSegs`，且每 block 的段必须
  按 `offset` 升序、首段 0、连续，否则提交时 `INVALID_ARGUMENT`
- **批量结果全有或全无**：libndskv 只返回失败 block 数、无法定位，故任何失败都让整个任务
  `IO_ERROR` 且所有 entryStatus 为 `IO_ERROR`（不产生 `PARTIAL_FAILED`）；已写入代码注释与 README
- `DeleteAsync` → 校验后提交立即成功的任务（libndskv 无删除接口）；`UnregisterRegions` 空实现
- 异步机制：提交时在调用线程做参数校验（失败同步返回、不分配 taskId），随后进入共享任务
  队列，由 **worker 线程池**（默认 4 个，`attrs["worker_thread_num"]` 配置，上限 16）
  并发执行；`IoOptions::prerequisite` 四个接口都支持，在 worker 上 IO 前执行一次（多
  worker 下会并发执行，回调需线程安全），失败则任务以该 Status 结束、异常 →
  `INTERNAL_ERROR`
- **不保证跨任务顺序**（含同一 key 的两个任务），read-after-write 请依赖 `Wait` 完成事件；
  `worker_thread_num=1` 时恰好 FIFO 但不是契约。任务队列无界，`maxInflightTasks` 不生效
- worker 生命周期跟随 `Init`/`Shutdown`：`Init` 创建线程池，`Shutdown` 先 drain 已提交任务
  再 join 全部 worker（结果仍可 `Wait` 取回）；构造函数不建线程，析构在未 `Shutdown` 时兜底。
  `Shutdown` 是终态：之后 `Init`/`RegisterRegions`/四个 IO 接口都返回 `NOT_INITIALIZED`
- `Check` 不消费（已完成/未知 id 都返回 true）；`Wait` 必消费（超时也消费），
  `timeoutMs==0` 用 `defaultWaitTimeoutMs`（为 0 时回退 100ms），未知 id → `TASK_NOT_FOUND`
- **`BinaryKey` → `blockIdLow` 固定小端**（`key[0]` 为最低字节，用移位而非 memcpy，
  与主机字节序无关），`blockIdHigh=0`，已有测试钉死

### 5. 单元测试（69 个，全绿）

| 文件 | 数量 | 覆盖 |
| --- | --- | --- |
| `tests/kv_client_config_test.cc` | 5 | draft 配置进 attrs、别名归一、`client.worker_thread_num` 归一、加载重置、缺文件 NOT_FOUND |
| `tests/kv_namespace_hash_test.cc` | 4 | seed、真实环境 kvns/nsid 对、参考值、稳定性 |
| `tests/nds_memory_test.cc` | 18 | 内存版 libndskv 的 put/get、offset、短写、MR 越界、批量/多段、value_size 配置等 |
| `tests/nds_kv_client_test.cc` | 52 | worker 线程池（默认 4、配置文件配置、上限 16、非法值拒绝、真并发证明、Init 建池/Shutdown 停池）、Shutdown 终态、注册门限、就绪状态码、参数校验、Query 前缀语义与 nsid 隔离、单段与多段 Load/Store、失败全有或全无、小端 key 编码、Delete、Check/Wait/超时消费、prerequisite 成功/失败/异常、并发提交 |

约定：client/memory 测试仅在 `NDS_KV_BACKEND=memory` 时参与构建；fixture 建临时目录写
`nds_wrapper.conf`（`value_size=4096`）与 client 配置，注册一块 pool（16×4096）后用
`Slot(i)`/`Stage(i, bytes)` 取已注册指针；每个用例 `SetUp` 调 `NDS::memory::Reset()`。

### 6. 头文件可见性约定

- `include/` = 公共 API（`kv_client.h`、`kv_types.h`），参与 install，不含第三方头
- `src/` = 内部实现（含内部头 `nds_kv_client.h`、`kv_namespace_hash.h`），不 install
- `third_party/` = `ndskv/nds_interface.h`（vendor）、`ndskv/memory/`、`xxhash/xxhash.h`；
  均不 install，仅库私有 include 路径

## 已修与遗留

- TSan 曾发现真实缺陷：worker 线程原先在构造函数成员初始化列表里启动，可能在 queue mutex
  构造前就加锁（UB）。现在线程只在 `Init()` 里创建（此时所有成员已构造），TSan 全量 0 告警。
- `libnds_kv_client.so` 现在真正依赖后端：`nm -D --undefined-only` 有 6 个 `NDS::*`，
  `NEEDED` 含 `libnds_kv_memory.so`（memory 后端）。
- 未做：无取消/限流/背压（`maxInflightTasks` 等配置被忽略）、`RegisteredMemory.tokenId` 恒 0、
  `KVBuffer.mrKey` 不参与（libndskv 只按地址校验 MR）、`Shutdown` 后不可重入（需新建 client）、
  无性能基准（`-DNDS_KV_BUILD_BENCH` 未实现；内存后端有全局锁，多 worker 收益只能真机验证）。
- 多 worker 的前提是厂商 SDK `nds_kv_*` 线程安全：真机 wrapper 数据路径无共享可写状态、
  `task_id` 用原子递增，客户端侧无阻塞，但真机并发验证由用户侧执行。
- 未在真机验证：`NDS_KV_BACKEND=external` 只做过编译路径设计，本机无 `libndskv.so`。
  真机语义参考：`~/dev/pynds_kv/vllm/NDS3.0/nds_wrapper.cpp`、`nds_c_adapter.cpp`。

## 已完成的设计决策（无需再讨论）

- `include/` 只放公共 API；第三方头下沉 `third_party/`，不安装、不进入下游 include 路径
- 后端选择用 `NDS_KV_BACKEND` + INTERFACE 目标 `nds_kv_backend`（配置期二选一，非运行时多态）
- `LoadFromFile` 不做异常包装，保持上游行为
- `XXH_INLINE_ALL` 以 PRIVATE 提供
- `BinaryKey -> blockIdLow` 小端；批量 IO 失败无 `PARTIAL_FAILED`；`Init` 后未注册返回
  `BUFFER_NOT_REGISTERED`；空输入与空 `kvns` 返回 `INVALID_ARGUMENT`；注册成功后重复
  `RegisterRegions` 返回 `INVALID_ARGUMENT`
- 多 worker 采用方案 A（共享队列 + N 消费者），**不保序**；worker 数由配置文件
  `client.worker_thread_num` 配置、默认 4、上限 16；`LoadFromFile` 为此新增一个白名单键
  （对上游的唯一扩展）
