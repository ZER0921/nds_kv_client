
# 实现目标

实现一个NDSKvClient类，实现kv_client.h中定义的KvClient接口
NDSKvClient基于libndskv来实现，相关接口定义在nds_interface.h的NDS命名空间中

# NDSKvClient实现设计

## 依赖集成方式

libndskv以一个动态库libndskv.so的方式提供，接口定义在nds_interface.h文件中
NDSKvClient类在构建时，通过动态链接的方式来集成

## 初始化和销毁接口

### Init接口

libndskv的init/initMulti接口需要传递待注册的内存段信息(地址和长度)，以及配置文件路径
而NDSKvClient在生命周期中是先调用Init接口进行初始化，然后调用RegisterRegions接口注册内存地址，最后调用其他接口来读写数据等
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


### Shutdown接口

libndskv没有shutdown相关接口，因此NDSKvClient的Shutdown接口为空实现，直接返回成功OK


### RegisterRegions接口

处理逻辑如下：
- 从regions参数中获取待注册的内存段信息(地址addr和长度size)，并保存
- 当内存段数量超过Init接口中指定的block_count时，调用libndskv的initMulti接口(传递的内存段数量可以超过block_count)；并在调用成功后设置registeredRegions参数，其中region即为注册的内存段，handle是一个从1开始递增的整数，而tokenId使用默认值0即可
- 当内存段数量没有达到Init接口中指定的block_count时，RegisterRegions接口立即返回，等待后续调用

### UnregisterRegions接口

libndskv没有unregister相关接口，因此NDSKvClient的UnregisterRegions接口为空实现，直接返回成功OK

## 数据访问接口

### 异步机制

NDSKvClient的QueryAsync/LoadAsync/StoreAsync/DeleteAsync接口都是异步的
如果异步任务提交成功，则返回值为成功OK，并设置出参taskId

Check接口查询异步任务完成状态
Wait接口阻塞等待异步任务完成，并获取任务结果

libndskv的isExists/get/batchGet/put/batchPut接口都是同步的
如何通过同步接口来实现异步任务机制，由你来设计实现

### nsid参数

libndskv的isExists/get/batchGet/put/batchPut接口都需要传递nsid参数

对于NDSKvClient的QueryAsync/LoadAsync/StoreAsync/DeleteAsync接口，options参数中的kvns字段经过哈希计算后可以获得nsid

哈希计算通过xxhash库来实现，代码位于xxhash.h头文件中，在构建时需要设置-DXXH_INLINE_ALL

具体计算过程如下

```cpp
#define HASH_SEED_VALUE (5381)
uint32_t nsid = XXH32(kvns.c_str(), kvns.size(), HASH_SEED_VALUE);
```

### blockId参数

libndskv的isExists/get/batchGet/put/batchPut接口都需要传递blockIdLow和blockIdHigh参数

对于NDSKvClient的QueryAsync/DeleteAsync接口，keys参数(CacheKey类型)可以转换为blockId参数
对于NDSKvClient的LoadAsync/StoreAsync接口，entries参数(KVBuffer类型)中的key字段(CacheKey类型)可以转换为blockId参数

具体转换过程如下
- key参数(CacheKey类型)必须持有BinaryKey类型，否则返回失败
- BinaryKey类型是一个8字节的byte数组，可以转换为uint64_t类型blockIdLow参数；至于使用大端还是小端字节序，你看下哪个更合适
- blockIdHigh参数固定为0

### QueryAsync接口

libndskv的isExists接口返回按照前缀匹配存在的block数量
例如，假定block1,block2,block4存在，block3不存在，则isExists({block1,block2,block3,block4})的返回值为2，即从第一个不存在的block开始全部判定为不存在

QueryAsync接口的返回结果通过Wait接口的TaskResult& result参数返回
status字段表示整个查询操作的执行结果
entryStatus表示每个key的查询结果，key存在则设置为StatusCode::ENTRY_KEY_EXIST，key不存在则设置为StatusCode::ENTRY_KEY_NOT_EXIST
queryResult表示更详细的查询结果：exists列表表示每个key是否存在，1为存在，0为不存在；prefixHitKeys表示前缀匹配存在的key数量；valueSizes固定为空列表


