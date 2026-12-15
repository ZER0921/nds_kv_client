
# 实现目标

实现一个NDSKvClient类，实现kv_client.h中定义的KvClient接口
NDSKvClient基于libndskv来实现，相关接口定义在nds_interface.h的NDS命名空间中


# NDSKvClient实现设计


## 依赖集成方式

libndskv以一个动态库libndskv.so的方式提供，接口定义在nds_interface.h文件中
NDSKvClient在构建时，通过动态链接的方式来集成libndskv


## 初始化和销毁接口

### Init接口

libndskv的init/initMulti接口需要传递待注册的内存段信息(地址和长度)，以及配置文件路径
而NDSKvClient在生命周期中是先调用Init接口进行初始化，然后调用RegisterRegions接口注册内存地址，最后再调用其他接口来读写数据
因此，在Init接口中并不能立即调用libndskv的init/initMulti接口，而是只能保存必要的初始化参数；等到上层应用调用RegisterRegions接口时，才去调用libndskv的init/initMulti接口

#### KvClientConfig实现

KvClientConfig的LoadFromFile方法基于一个配置文件来初始化一个KvClientConfig实例

配置文件是key=value形式的，内容如下：
view.config_path=/path/to/nds_config.conf
client.contiguous_block_affinity.block_count=1

LoadFromFile方法解析配置文件，将key/value信息保存到KvClientConfig实例的attrs成员中
注意，client.contiguous_block_affinity.block_count键在保存到attrs中时，重命名为contiguous_block_affinity.block_count

#### Init处理逻辑

Init接口仅保存KvClientConfig实例中attrs的两个配置参数
- view.config_path表示调用initMulti时的配置文件路径
- contiguous_block_affinity.block_count表示待注册的内存段数量；RegisterRegions接口在接收相应数量的内存段后，调用initMulti接口

此外，NDSKvClient的异步任务由worker线程池执行，线程在Init接口中创建（不在构造函数中创建，避免线程在本对象成员构造完成前就开始运行）；因此重复调用Init接口时不会重复创建线程
worker线程数从配置文件的client.worker_thread_num键读取（解析后放入attrs["worker_thread_num"]），默认4个，上限16个（超过按16处理），非法值（含0）时Init返回INVALID_ARGUMENT

### Shutdown接口

libndskv没有shutdown相关接口，Shutdown接口不调用libndskv，但需要管理自己创建的worker线程池
- 先等待已提交的异步任务全部执行完成（排空），再停止并join所有worker线程
- Shutdown返回成功OK；此后该实例进入终态，Init/RegisterRegions/QueryAsync/LoadAsync/StoreAsync/DeleteAsync均返回StatusCode::NOT_INITIALIZED，如需继续使用请新建实例
- Shutdown可重复调用；未调用Shutdown就析构时，由析构函数兜底停止worker线程
- 排空后完成的任务结果仍然可以通过Wait接口取回

### RegisterRegions接口

处理逻辑如下：
- 从regions参数中获取待注册的内存段信息(地址addr和长度size)，并保存
- 当内存段数量 >= Init接口中指定的block_count时，调用libndskv的initMulti接口(传递的内存段数量可以超过block_count)；并在调用成功后设置registeredRegions参数，其中region即为注册的内存段，handle是一个从1开始递增的整数，而tokenId使用默认值0即可
- 当内存段数量 < Init接口中指定的block_count时，RegisterRegions接口立即返回，等待后续调用

### UnregisterRegions接口

libndskv没有unregister相关接口，因此NDSKvClient的UnregisterRegions接口为空实现，直接返回成功OK


## 数据访问接口

### 异步机制

NDSKvClient的QueryAsync/LoadAsync/StoreAsync/DeleteAsync接口都是异步的
如果异步任务提交成功，则返回值为成功OK，并设置出参taskId

Check接口查询异步任务完成状态
Wait接口阻塞等待异步任务完成，并获取任务结果

libndskv的isExists/get/batchGet/batchGetSegs/put/batchPut/batchPutSegs接口都是同步的
NDSKvClient的异步机制：提交接口在调用线程完成参数校验（校验失败同步返回错误，不分配taskId），随后把任务放入共享队列，由Init接口创建的worker线程池并发执行同步的libndskv接口，任务完成后通知结果等待者
libndskv没有"提交/等待"分离的接口，单次调用即阻塞到IO完成，因此IO重叠只能依赖多线程：worker线程数即客户端允许的最大IO并发度
不保证跨任务顺序（后提交的任务可能先执行、先完成，包括操作同一key的两个任务）；需要read-after-write的场景应由调用方等待前一个任务的Wait完成事件。worker_thread_num=1时恰好按提交顺序执行，但不属于契约
由于多个worker并发执行，IoOptions::prerequisite会被并发调用，回调必须线程安全；任务队列无界，目前不做背压

### nsid参数

libndskv的isExists/get/batchGet/batchGetSegs/put/batchPut/batchPutSegs接口都需要传递nsid参数
对于batch接口，虽然nsids参数是一个列表，但其中的所有成员都是相等的，对应同一个nsid

对于NDSKvClient的QueryAsync/LoadAsync/StoreAsync/DeleteAsync接口，options参数中的kvns字段经过哈希计算后可以获得nsid

哈希计算通过xxhash库来实现，代码位于xxhash.h头文件中，在构建时需要设置-DXXH_INLINE_ALL

具体计算过程如下

```cpp
#define HASH_SEED_VALUE (5381)
uint32_t nsid = XXH32(kvns.c_str(), kvns.size(), HASH_SEED_VALUE);
```

### blockId参数

libndskv的isExists/get/batchGet/batchGetSegs/put/batchPut/batchPutSegs接口都需要传递blockIdLow和blockIdHigh参数

对于NDSKvClient的QueryAsync/DeleteAsync接口，keys参数(CacheKey类型)可以转换为blockId参数
对于NDSKvClient的LoadAsync/StoreAsync接口，entries参数(KVBuffer类型)中的key字段(CacheKey类型)可以转换为blockId参数

具体转换过程如下
- key参数(CacheKey类型)必须持有BinaryKey类型，否则返回失败
- BinaryKey类型是一个8字节的byte数组，可以转换为uint64_t类型blockIdLow参数；至于使用大端还是小端字节序，你看下哪个更合适
- blockIdHigh参数固定为0

### QueryAsync接口

QueryAsync接口通过调用libndskv的isExists接口来实现
blockId和nsid参数，按照前述方式获取

libndskv的isExists接口返回按照前缀匹配存在的block数量
例如，假定block1,block2,block4存在，block3不存在，则isExists({block1,block2,block3,block4})的返回值为2，即从第一个不存在的block开始全部判定为不存在

QueryAsync接口的返回结果通过Wait接口的TaskResult& result参数返回
- status字段表示整个查询操作的执行结果
- entryStatus表示每个key的查询结果，key存在为StatusCode::ENTRY_KEY_EXIST，key不存在为StatusCode::ENTRY_KEY_NOT_EXIST
- queryResult表示更详细的查询结果：exists列表表示每个key是否存在，存在为1，不存在为0；prefixHitKeys表示前缀匹配存在的key数量；valueSizes固定为空列表

### LoadAsync接口

LoadAsync接口通过调用libndskv的batchGet/batchGetSegs接口来实现

调用参数的处理逻辑如下
- blockId和nsid参数，按照前述方式获取
- 遍历entries参数(每个entry是KVBuffer类型的参数)，按照key字段对所有的entry进行聚类
- 如果一个key只对应一个entry，则该block只对应一段数据段
  使用entry中的buffer.region中的addr和size字段作为blockAddr和length参数，使用entry中的offset字段作为offset参数
- 如果一个key对应多个entry，则该block对应多段数据段
  首先对该key对应的所有entry按照offset进行升序排列，如果第一个entry的offset不为0，或所有entry数据段不连续，则返回错误
  然后使用所有entry中的buffer.region中的addr和size字段作为segAddr和segLength参数
- 如果所有的key都只对应一个entry，则调用libndskv的batchGet接口；每个key对应所有vector参数中的一个成员
- 如果至少有一个key对应多个entry，则调用libndskv的batchGetSegs接口；参数的组装方式参考batchGetSegs函数的注释
- 注意，无论是调用batchGet还是batchGetSegs接口，都不要改变key/block的排列顺序，使用输入参数中的原有顺序

返回结果通过Wait接口的TaskResult& result参数返回
- status字段表示整个加载操作的执行结果，所有entry全部成功为StatusCode::OK，部分失败为StatusCode::PARTIAL_FAILED
- entryStatus表示每个entry的加载结果，成功为StatusCode::OK，失败为StatusCode::IO_ERROR
  注意，如果一个key包含多个entry，那么每个entry在entryStatus中都会对应一个成员

### StoreAsync接口

StoreAsync接口通过调用libndskv的batchPut/batchPutSegs接口来实现

调用参数和返回结果的处理逻辑，与LoadAsync接口中的处理逻辑类似

### DeleteAsync接口

libndskv中没有提供delete接口
因此，DeleteAsync接口提交一个固定返回成功的异步操作，然后返回成功

返回结果通过Wait接口的TaskResult& result参数返回
- status字段表示整个删除操作的执行结果，固定为StatusCode::OK
- entryStatus表示每个key的删除结果，固定为StatusCode::OK


## 不优雅实现

受限于libndskv的现有接口实现，NDSKvClient中存在一些不太优雅的实现，但不影响功能实现
- libndskv的init/initMulti接口需要传递配置文件路径，因此NDSKvClient的KvClientConfig配置文件中还有一个nds_config.conf配置文件路径
  并且，同目录下还要有一个nds_wrapper.conf配置文件
- libndskv没有单独的registerMemory接口，只能在初始化时传递待注册的内存段信息
  因此NDSKvClient的KvClientConfig配置文件中要事先指定待注册内存段的数量，并在RegisterRegions接口中调用libndskv的initMulti接口
- libndskv的isExists接口没有返回block的valueSize，因此NDSKvClient的QueryAsync接口返回的queryResult.valueSizes固定为空
- libndskv没有shutdown/unregister/delete相关接口，因此NDSKvClient的Shutdown/UnregisterRegions/DeleteAsync接口是空实现
- libndskv的相关接口使用nsid参数，而NDSKvClient的相关接口使用kvns参数，导致NDSKvClient硬编码了kvns到nsid的转换算法

