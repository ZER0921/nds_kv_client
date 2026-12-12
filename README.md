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
third_party/          # 第三方依赖（vendor 副本 / 单头库），仅库自身可见
  ndskv/nds_interface.h    libndskv 的 C/C++ 接口声明（NDS::* / c_*）
  ndskv/memory/            内存版 libndskv（仅实现 NDS::*，用于本地测试），另有 README
  xxhash/xxhash.h          xxHash v0.8.3
tests/
  kv_client_config_test.cc  KvClientConfig 单元测试
  kv_namespace_hash_test.cc kvns -> nsid 散列单元测试
  nds_memory_test.cc        内存版 libndskv 单元测试（仅 NDS_KV_BACKEND=memory 时构建）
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
