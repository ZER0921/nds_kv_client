# TODO

- 我之前写draft.md时，没有考虑到worker线程
  将worker线程的创建和销毁分别移到Init和Shutdown函数中，并同步更新相关文档

- 输出一个测试用例列表，描述每个用例的测试场景

- 使用单worker线程提交异步任务，会不会存在性能瓶颈

