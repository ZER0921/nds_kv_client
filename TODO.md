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

- [x] 分析：使用单 worker 线程提交异步任务，会不会存在性能瓶颈 → 已落地为多 worker
  - 结论：客户端 CPU 开销微秒级可忽略，唯一串行点是"libndskv 只有阻塞式接口"，
    单 worker 会让 IO 完全不重叠；批量化解决吞吐，多线程解决延迟/小批量
  - 采用**方案 A**（共享队列 + N 消费者，不保序）：`worker_thread_num` 配置、默认 4、上限 16
  - 未做：背压/限流（`maxInflightTasks` 仍不生效）、按 key 保序的依赖链（方案 E，已评估放弃）、
    性能基准（`-DNDS_KV_BUILD_BENCH`）、真机并发验证（用户侧执行）
  - 前提：厂商 SDK `nds_kv_*` 线程安全；真机 wrapper 数据路径无共享可写状态、`task_id` 原子

- [ ] 输出一个测试用例列表，描述每个用例的测试场景
  - 范围：`tests/` 下 4 个测试文件共 74 个用例（client 48 + memory 18 + config 4 + hash 4）
  - 期望形式待定：按文件分组、每条一行（用例名 + 场景 + 关键断言），
    落在哪个文件也待定（`README.md` 的测试章节 / 单独的 `TESTCASES.md`）
  - 注：`tests/` 里的测试代码本身已带分节注释，可作为整理的素材
