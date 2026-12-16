# Row-based Aggregation Design

## 动机和概要设计
目前bolt里的问题：
- column-based agg计算会导致聚合函数计算时，在随机的行之间跳转，导致严重的cache miss。
    - 列转行的时候，变长部分buffer没有局部性，有type-dispatching成本


- Partial Aggregate -> Project (Hash Partitioning expression)，现状：
    - keys部分的数据， RowContainer和 Vector有重复，占据内存
    - Partial Aggregate的 getOutput，但是数据不能及时释放，在后面的partitioning过程（Project/ShuffleWriter）又有一份数据，peak memory几乎翻倍。
    - 有 Row to Row 的序列化成本

- Shuffle Reader -> Final Aggregate 过程的现状：
    - 有 Row 到 Column的转换成本
    - 再次按列计算，导致随机跳行计算

- 在Spill场景，当前 row-based spill 在需要合并同一 key 的多个状态时，会把读回行中的 accumulator 中间状态提出来，转成 Vector，再调用 addIntermediateResults() 更新目标 accumulator。 这里有非常重的但是无谓的行列转换和type-dispatching。


## 详细设计

### 约束
满足下列条件，才走 Tuple based Agg
- QueryConfig 配置了 enableTupleAgg
- QueryConfig 打开了 jit
- 所有的agg functions 都没有 sortingKeys
- supportAccumulatorSerde
- mayPushdown == false
- 所有的 agg fuctions 都支持 tuple-based computing

###  AggregateFunction API

首先给 bolt::Aggregate 增加接口
```cpp
virtual bool supportTupleBasedComputing() {
  // 约束：
  // 为了控制影响范围，先限定在 sum(integer/double/float), avg(integer/double/float) 上实现 POC
}
```

在 input 为 tuple的情况下，比如 Spill之后的merge， final agg场景，我们需要读取tuple的数据，并更新 aggregate state，所有需要给 `bolt::Aggregate` 增加增加 tuple-based 版本的 函数接口：
- addRawInput
- addIntermediateResults
- addSingleGroupRawInput
- addSingleGroupIntermediateResults

（仅仅给 supportTupleBasedComputing() 的 aggregate增加具体实现，其他默认是 not implemented。）


### addInput

- 如果input是 Vector 格式，继续沿用现在的逻辑。 但是，对
- 如果 input 是 Tuple 格式，生成 tuple-based JIT 版本。

### getOutput

- 格式是 Tuple格式输出
-
对于grouping keys， row block 和 heap block 并不需要改动。对于accumulator的变长部分buffers，需要分配新的 heap block，把accumulator的变长部分buffer复制到新的heap block，并增加 TupleChunkPart，建立 rows 到 row / heap block 的映射。

### Spill
- 先排序，然后copy构建新的 row block 和 heap block，直接写 row block 和 heap block，攒了一个batch就通过 buffer manager unpin，避免序列化。
- addIntermediateResultsTuple



keys, payload

### Shuffle

TupleChunk
无序列化的 Row-based

##

响应内存仲裁

