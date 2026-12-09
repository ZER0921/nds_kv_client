# 内存版 libndskv

`nds_interface.h` 中 `NDS::*` C++ 接口的内存实现，用于在没有真实 NDS 部署的环境里开发
`NDSKvClient`、跑本地验证和单元测试。C 接口（`c_*`）未实现，客户端只依赖 C++ 接口。

## 和真实 libndskv 的关系

- 导出**同名符号**（`NDS::init/initMulti/isExists/get/batchGet/batchGetSegs/put/batchPut/batchPutSegs`），
  因此二者只能链接其一，由 CMake 的 `NDS_KV_BACKEND` 选择（见根目录 `README.md`）。
- 语义按客户端可观察行为对齐真实 wrapper：

| 行为 | 说明 |
| --- | --- |
| key | 完整 80-bit `(keyLow, keyHigh)`，以 `nsid` 分区 |
| 内存区域 | 读写地址必须落在 `init/initMulti` 注册的区间内，否则返回错误 |
| slot | 每个 block 是一个 `value_size` 字节的 slot，`offset/length` 寻址其中一段 |
| 短写 | 写长度可小于 slot；未写入的尾部读出来是 0 |
| 批量校验 | 各并行数组长度必须一致；同一 `(nsid, key)` 重复出现会被拒绝 |
| 多段 | 同一 block 的各段从 slot offset 0 按长度前缀和依次铺开 |
| `isExists` | 返回请求中**从头开始连续存在**的 block 数量 |
| 返回值 | 单键接口 `0`/`-1`；批量接口返回失败 block 数，参数非法返回 `-1` |

- 刻意省略的部分（不影响客户端逻辑）：key 打散（`key_scatter`）、4096 页对齐要求、
  读写 batch/REQ 打包与异步 task、盘框的读放大对齐。

## value_size 配置

默认 32 MiB，与真实 wrapper 一致。可在 `init/initMulti` 的 `path_nds_config` 同目录放一个
`nds_wrapper.conf`，本实现识别以下键（其它键忽略）：

```ini
value_size_kb=64              # 全局 value size（KB）
value_size_mb=0.5             # 或按 MB 指定（支持小数）
value_size_kb_nsid7=8         # 按 nsid 覆盖
value_size=4096               # 非真实键，仅本实现支持，便于测试
```

## 测试辅助接口

`nds_memory.h` 提供三个**仅测试用**扩展（不属于 libndskv API，生产代码不要使用）：

```cpp
NDS::memory::Reset();              // 清空存储与 MR 注册，恢复默认配置
NDS::memory::BlockCount();         // 当前存储的 block 数
NDS::memory::ValueSize(nsid);      // 生效的 value size
```

## 调试

默认静默。设置 `NDS_MEM_VERBOSE=1` 后，被拒绝的调用与注册信息会打印到 stderr：

```bash
NDS_MEM_VERBOSE=1 ./build/tests/nds_kv_client_test --gtest_filter='NdsMemoryTest.*'
```
