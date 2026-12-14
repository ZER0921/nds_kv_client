# TODO

## 已完成

- [x] 将 worker 线程的创建和销毁分别移到 Init 和 Shutdown 函数中，并同步更新相关文档
  - 提交：`a793faa move worker thread lifecycle into Init and Shutdown`
  - 构造函数不再创建线程；`Init` 通过幂等的 `StartWorker()` 创建，`Shutdown` 先
    drain 已提交任务再 join（结果仍可 `Wait` 取回），析构函数兜底 `StopWorker()`
  - `Shutdown` 为终态：之后 `Init`/`RegisterRegions`/四个 IO 接口返回 `NOT_INITIALIZED`
  - 顺带修掉 `Enqueue` 与 `Shutdown` 的竞态（`workerRunning_` 在队列锁内维护），
    并删除因此失效的 `idleCv_`/`pending_`
  - 已更新：`src/nds_kv_client.h` 类注释、`README.md`（生命周期/异步任务）、
    `STATUS.md`、`draft.md`；新增 4 个用例（含 `/proc/self/task` 线程数验证）

## 待办

- [ ] 分析：使用单 worker 线程提交异步任务，会不会存在性能瓶颈
  - 关注点：串行化导致 IO 无并发（吞吐 ≈ 1 / 单次 libndskv 同步调用耗时）、
    批量粒度是否足够大、worker 上的 `IoOptions::prerequisite` 与数据拷贝占比、
    `tasks_` 表在多任务下的锁竞争
  - 可能的改进方向（需先确认 libndskv 的并发安全性）：
    按 nsid / key 分片的多 worker、提交线程直接执行（inline）策略、
    任务队列限流（复用 `KvClientConfig::maxInflightTasks`）

- [ ] 输出一个测试用例列表，描述每个用例的测试场景
  - 范围：`tests/` 下 4 个测试文件共 74 个用例（client 48 + memory 18 + config 4 + hash 4）
  - 期望形式待定：按文件分组、每条一行（用例名 + 场景 + 关键断言），
    落在哪个文件也待定（`README.md` 的测试章节 / 单独的 `TESTCASES.md`）
  - 注：`tests/` 里的测试代码本身已带分节注释，可作为整理的素材
