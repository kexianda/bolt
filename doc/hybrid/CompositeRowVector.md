# CompositeRowVector 在 Hash Aggregation 中的实现

`CompositeRowVector` 用来传递分组聚合的中间状态。Partial Aggregation 把每个分组的 key 提取为列向量，供下游计算分区，同时把包含 key 和 accumulator 的完整物理行写入缓冲区。Shuffle 可以按分区搬运这些行。Final Aggregation 收到后，再从行中提取 key 和中间聚合列，继续合并。

## 一批数据里有什么

以 `GROUP BY k1, k2`、计算 `SUM(x), AVG(y)` 为例，Partial 输出的逻辑 schema 包含两个 key 和两个聚合中间结果。创建向量时，`createInternal()` 只给选中的列分配 child vector。因此下游能通过 `childAt(0)` 读到 `k1`，而 `AVG` 的 accumulator 要通过行指针读取。`childAt()` 会检查列是否有效。[类型定义](../../bolt/vector/ComplexVector.h#L317) · [创建逻辑](../../bolt/vector/ComplexVector.cpp#L1405)

| 成员 | 保存的内容 | 用途 |
| --- | --- | --- |
| `children_`、`validChildren_` | 已物化的列及其有效位。有效位按**列号**索引 | Partial 通常只物化 grouping keys；shuffle 读端可以不物化任何列 |
| `rowBuffer_` | 这个 batch 持有的行数据缓冲区 | 行内容的生命周期由向量持有的缓冲区决定 |
| `rows_` | 按逻辑行号索引的指针 | Partial 输出时指向每行的长度头；物理上可分段分配 |
| `rowOffset_`、`rawRows_` | 从行首到行体的偏移，以及按需生成的行体指针 | 偏移为零时直接返回 `rows_`；有长度头时跳过它 |
| `rowToBufferMapping_` | 每个连续写入区段的起始行号、首地址、行数和字节数 | `RowInfoTracker` 记录区段；`deepCopyAndMakeContinuous()` 逐段复制，并生成每个逻辑行在目标缓冲区中的 offset |

## Partial 到 Final 的数据流

1. **Partial 更新分组。** 哈希查找把每条输入映射到 `lookup_->hits` 中的 group row。`GroupingSet` 仍按聚合函数遍历，对每个函数调用 `addRawInput()` 更新对应分组的 accumulator。Composite 出现在这些分组准备输出时。[聚合更新循环](../../bolt/exec/GroupingSet.cpp#L293)

2. **Partial 生成 Composite。** `prepareOutput()` 用 grouping keys 设置有效列。`extractGroupsInRowFormat()` 将 key 写入 child vectors，随后 `convertRowsFromContainerRows()` 为整批行分配空间，逐行调用 `ContainerRow2RowSerde::serialize()`，回填行长并登记指针。因此 key 同时存在于列向量和序列化行里。发生行式 spill merge 时，已确认唯一且无需合并的行还可以直接复制已有行体，再补长度头。[输出创建](../../bolt/exec/HashAggregation.cpp#L418) · [提取 key](../../bolt/exec/GroupingSet.cpp#L840) · [写入行体](../../bolt/exec/GroupingSet.cpp#L2275) · [唯一行输出](../../bolt/exec/GroupingSet.cpp#L1440)

3. **Spark Shuffle 按分区传递行。** 在 `BoltShuffleWriter::splitCompositeVector()` 路径上，writer 从首列读取 PID 并确定每行的分区。`ShuffleRowToRowConverter` 把各段行数据复制到连续内存，再按分区收集行地址。Spark planner 对某些 shuffle 前后的投影有专门处理，例如可以跳过对 `AVG` 中间 `ROW` 的拆列和重组；`FilterProject` 可用 `moveto()` 将已有行缓冲区转交给输出向量。[分区与写出](../../bolt/shuffle/sparksql/BoltShuffleWriter.cpp#L2421) · [连续化复制](../../bolt/shuffle/sparksql/ShuffleColumnarToRowConverter.cpp#L189) · [投影识别](../../bolt/exec/LocalPlanner.cpp#L782) · [缓冲区转移](../../bolt/exec/FilterProject.cpp#L323)

4. **Final 恢复中间列并合并。** Shuffle 读端的 `convertToComposite()` 可以只复制行体，不创建 key 列。支持 Composite 输入的 `HashAggregation::addInput()` 识别该类型后，调用 `GroupingSet::convertCompositeInput()`。后者对每个 `rawRows()` 指针执行 `deserialize(..., false)`，原地修复行内引用；随后用 `rowToColumnVector()` 提取 key，用各聚合函数的 `extractAccumulators()` 提取中间列。下游再通过普通聚合路径的 `addIntermediateResults()` 合并。[Shuffle 读端](../../bolt/shuffle/sparksql/ShuffleRowToColumnarConverter.cpp#L52) · [Final 输入](../../bolt/exec/HashAggregation.cpp#L279) · [行转中间列](../../bolt/exec/GroupingSet.cpp#L2217)

### 行长和行体由谁写

```text
Partial 端 rows_[i]
    │
    ▼
[ 4 字节行体长度 ][ 固定前缀 ][ 变长字段内容 ][ accumulator 附加数据 ][ 对齐填充 ]
                   ▲
                   │
              rawRows()[i]
```

外层的 4 字节长度由 `GroupingSet` 写入，记录对齐后的行体大小，不包含长度头本身。`ContainerRow2RowSerde` 只处理行体。固定前缀保留物理字段、null bits 和 accumulator 的固定部分；行外字符串、复杂字段以及支持自定义 serde 的 accumulator 按顺序追加数据。读端依赖匹配的 `RowFormatInfo` 解读这些字节。`deserialize(..., false)` 会把变长引用改为指向当前缓冲区，只是不推进传入的行指针。因此不能从逻辑 schema 相同推导出两种物理布局的原始行可以直接互读。[行长度头](../../bolt/exec/GroupingSet.cpp#L2275) · [布局描述](../../bolt/exec/RowContainer.h#L2118) · [序列化与反序列化](../../bolt/exec/ContainerRow2RowSerde.cpp#L20)

## 哪些查询会走这条路径

`hashaggregation_composite_output_enabled` 默认是 `false`。开启后，Hash Aggregation 还要求有分组 key 和聚合函数、没有 DISTINCT 聚合或聚合内部排序，每个 accumulator 为固定大小或支持 accumulator serde，且合并后的 alignment 为 1。聚合函数数量须达到 `key 数 × hashaggregation_composite_output_accumulator_ratio`，该比例默认是 5。这里检查的是聚合状态能否按行传递，实际发生 spill 不是前提。[配置默认值](../../bolt/core/QueryConfig.h#L963) · [执行条件](../../bolt/exec/HashAggregation.cpp#L139)

只有 `kPartial` 可以产生 Composite 输出。运行时指标 `aggregationOutputCompositeVector` 记录算子是否具备该输出能力；如果执行中放弃 partial aggregation，后续批次会走普通中间向量输出分支。分析性能时，应区分聚合更新和中间结果传输：当前宽表 benchmark 调用 `singleAggregation()`，能比较 `RowContainer` 布局对单阶段聚合的影响，不能据此衡量 Partial → Shuffle → Final 的 Composite 传输收益。[输出能力指标](../../bolt/exec/HashAggregation.cpp#L184) · [放弃 partial 的分支](../../bolt/exec/HashAggregation.cpp#L558) · [宽表 benchmark 的执行计划](../../bolt/exec/benchmarks/WideAggregationLayoutBenchmark.cpp#L96)
