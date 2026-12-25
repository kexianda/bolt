# Row-based Aggregation Design

## 动机和目标
动机：
Sort/ Agg / Join 等算子逻辑上，是按行计算的，按行计算更加cache-friendly。这个设计文档仅仅涉及 partial agg 到 final agg的重新实现。


目前bolt agg 算子里：
- 计算的时候，跳行计算，cache miss rate高
- 虽然加了row-based的spill 和 shuffle，但还是有 row-row转换，还有row的
- agg 算子的getOutput的过程不能及时销毁释放的内存，占用内存
- 对 accumulator(agg function state) 做转换的成本

目标：
Partial Agg -> Project(Partitioning) -> Shuffle -> Final Agg 这条Pipeline上
    - 按行计算，final agg直接按行读，按行update agg function state
    - Partial Agg 输出、Shuffle、Spill 和 Final Agg 输入共享同一种只读 Tuple 中间结果布局，避免行列转换或行行转换，避免序列化，直接Shuffle
    - 降低内存，agg算子getOutput的时候，及时释放内存。
    - Spill时，不做行列转换，直接按行Spill，按行进行merge


## 目标与数据流

Partial Agg 继续读列。**Partial Agg 输出、Shuffle、Spill 和 Final Agg 输入共享同一种只读 Tuple 中间结果布局**。
Final Agg 从已 pin 的 Tuple 直接读取字段，按分组键找到目标 accumulator 并合并。最终 SQL 结果仍按下游要求输出。

```text
RowVector → Partial Agg.addRawInput → 可变分组状态
                                         │ 导出 intermediate values
                                         ▼
                         TupleChunk（keys + intermediate values）
                                         │ 分区 / Shuffle / 读回
                                         ▼
                           Final Agg.addIntermediateResultsTuple
                                         │
                                         ▼
                                  可变分组状态 → 最终结果

Partial / Final 的可变分组状态 → 排序、导出 Tuple → Spill run
                                                   │ 读回归并
                                                   └→ 同一套 Tuple merge
```

当前 Partial 输出到 Project / ShuffleWriter 时，RowContainer 和 Vector 可能同时持有分组键和变长数据。
Shuffle Reader 和 Spill merge 又要把行还原成列，再按聚合函数多次访问分散的目标组。
本设计让分区表达式直接读 Tuple，按批移交输出，减少重复持有、行列转换和按列反复访问目标组的成本。
哈希查找仍可能随机访问目标组，收益需要实测。

## agg function state 梳理

对于没有额外内存的 accumulator 处理很简单，直接跟随
这里的“额外内存”指 **accumulator 固定槽之外持有的内存**，包括 HashStringAllocator 分配、STL 容器的元素区以及聚合对象持有的 Vector。
固定槽本身通过 `accumulatorFixedWidthSize()` 计入分组行；`sizeof(AccumulatorType)` 只包含容器或引用的本体，不包含其指向的数据。
输出 Vector、解码临时区和分组键的变长内存不计入下表。

`T`、`K`、`V`、`C` 分别表示实际绑定的元素、键、值和比较键类型；只列源码支持的重载，不表示任意类型组合都可用。

### 需要行外内存的 accumulator

| 注册范围 | 函数 / 重载 | 固定槽中的状态 | 额外内存及增长方式 | 源码 |
| --- | --- | --- | --- | --- |
| Presto / Spark 共用 | `arbitrary` / `any_value`：VARCHAR、VARBINARY、ARRAY、MAP、ROW | `SingleValueAccumulator` | 用 HashStringAllocator 保存一个获选值的序列化内容，大小随该值变化；定长标量重载直接内联 | [ArbitraryAggregate](../../bolt/functions/prestosql/aggregates/ArbitraryAggregate.cpp) |
| Presto / Spark 共用 | `min` / `max`：VARCHAR、VARBINARY | `SingleVarcharAccumulator` | 短字符串内联；长字符串的字节位于行外，保留当前极值及其分配容量 | [SingleVarcharAccumulator](../../bolt/functions/lib/aggregates/SingleValueAccumulator.h#L88)、[MinMaxAggregates](../../bolt/functions/prestosql/aggregates/MinMaxAggregates.cpp) |
| Presto / Spark 共用 | `min` / `max`：ARRAY、MAP、ROW | `SingleValueAccumulator` | 保存当前极值的序列化内容，嵌套值大小决定空间 | [MinMaxAggregates](../../bolt/functions/prestosql/aggregates/MinMaxAggregates.cpp) |
| Presto / Spark 共用 | `min(x,n)` / `max(x,n)` | `MinMaxNAccumulator<T,Compare>`：`n`、`heapValues` | `vector<T,StlAllocator<T>>` 候选堆，按实际候选数增长，逻辑上最多保留 `n` 个值；定长元素也需要行外数组 | [MinMaxNAccumulator](../../bolt/functions/prestosql/aggregates/MinMaxAggregates.cpp#L658) |
| Presto | `min_by(v,c)` / `max_by(v,c)`：V 或 C 使用非内联状态 | value、comparison、value-null 标记；非内联字段用 `SingleValueAccumulator` | 获选 value 或 comparison 的序列化内容；两者均走内联标量特化时没有行外分配。共享 traits 未把 `int128_t` 列为内联类型，HUGEINT/长 DECIMAL 也需按实际特化判断 | [MinMaxByAggregatesBase](../../bolt/functions/lib/aggregates/MinMaxByAggregatesBase.h#L40) |
| Spark | `min_by` / `max_by`：V 或 C 使用非内联状态 | 同一套 `MinMaxByAggregateBase` 状态 | 与 Presto 二参数实现一样按获选值分配；比较和 NULL 语义由 Spark 实现决定 | [Spark MinMaxBy](../../bolt/functions/sparksql/aggregates/MinMaxByAggregateInternal.h)、[共享状态](../../bolt/functions/lib/aggregates/MinMaxByAggregatesBase.h) |
| Presto / Spark 共用 | `min_by(v,c,n)` / `max_by(v,c,n)` | `MinMaxByNAccumulatorTypeTraits` 选择的候选队列及 `n` | 至多 `n` 对 value/comparison 的堆；字符串特化另保存字符串内容，复杂类型特化另保存序列化值 | [MinMaxByN 状态](../../bolt/functions/prestosql/aggregates/MinMaxByAggregates.h) |
| Presto | `first` / `last`：VARCHAR、VARBINARY、ARRAY、MAP、ROW | `optional<SingleValueAccumulator>` | 保存获选值的序列化内容；定长标量重载用 `optional<T>` 内联 | [Presto FirstLast](../../bolt/functions/prestosql/aggregates/FirstLastAggregate.cpp) |
| Spark | `first` / `first_ignore_null` / `last` / `last_ignore_null`：VARCHAR、VARBINARY、ARRAY、MAP、ROW | `optional<SingleValueAccumulator>` | 保存获选值，区分未设置和已设置 NULL；定长标量内联，UNKNOWN 不产生非空值 payload | [Spark FirstLast](../../bolt/functions/sparksql/aggregates/FirstLastAggregate.cpp) |
| Presto / Spark 共用 | `array_agg` / Presto 版 `collect_list` | `ArrayAccumulator`：`ValueList` | HashStringAllocator 保存累计元素及 NULL 信息；按累计元素数量和内容增长 | [ArrayAggAggregate](../../bolt/functions/prestosql/aggregates/ArrayAggAggregate.cpp) |
| Spark | `collect_list`：定长标量 | adapter `AccumulatorType`：`vector<T,StlAllocator<T>>` | 所有非 NULL 元素的连续数组，保留重复，随元素数增长 | [TypedCollectListAggregate](../../bolt/functions/sparksql/aggregates/CollectListAggregate.cpp) |
| Spark | `collect_list`：VARCHAR、VARBINARY、复杂类型 | adapter `AccumulatorType`：`ValueList` | 字符串通过 `appendStringView` 保存，复杂值通过序列化保存；随累计内容增长 | [CollectListAggregate](../../bolt/functions/sparksql/aggregates/CollectListAggregate.cpp) |
| Presto / Spark 共用 | `collect_set` | `SetAccumulator<T>` 及字符串/复杂类型特化 | 去重哈希集合；字符串另存字节，复杂值另存可比较的序列化内容，随唯一值数量和内容增长 | [CollectSetAggregate](../../bolt/functions/lib/aggregates/CollectSetAggregate.h)、[ValueSet](../../bolt/functions/lib/aggregates/ValueSet.h) |
| Presto / Spark 共用 | `set_agg` / `set_union` | 同一套 `SetAccumulator<T>` 特化 | 唯一值集合；`set_union` 将输入数组元素加入集合 | [SetAggregates](../../bolt/functions/prestosql/aggregates/SetAggregates.cpp)、[SetBaseAggregate](../../bolt/functions/lib/aggregates/SetBaseAggregate.h) |
| Presto internal | `$internal$count_distinct` | 同一套 set 状态 | 保存精确唯一值集合；最终结果为计数不意味着 accumulator 只有一个整数 | [内部注册与实现](../../bolt/functions/prestosql/aggregates/SetAggregates.cpp) |
| Presto / Spark 共用 | `array_addition` | `ArrayAccumulator`：数组长度、索引、初始化标记 | 真正的按位置累计值由聚合对象的 `resultVectors_` 持有，固定槽只保存索引；空间随数组长度和分组数增长 | [ArrayAdditionAggregate](../../bolt/functions/prestosql/aggregates/ArrayAdditionAggregate.cpp) |
| Presto / Spark 共用 | `array_count` | `ArrayAccumulator`：`ValueList` 和数组索引等 | 同时涉及 `ValueList` 和聚合对象的 `aggregatedVectors_`，释放分组时还需处理对应 Vector 引用 | [ArrayCountAggregate](../../bolt/functions/prestosql/aggregates/ArrayCountAggregate.cpp) |
| Presto / Spark 共用 | `histogram` | value → count 的 `Accumulator<T>` | 哈希表随唯一值数增长；字符串特化另持有 `Strings` | [HistogramAggregate](../../bolt/functions/prestosql/aggregates/HistogramAggregate.cpp) |
| Presto / Spark 共用 | `map_agg` / `map_union` | `MapAccumulator<K>` 及字符串/复杂 key 特化 | key → value 位置哈希表和 `ValueList`；非内联 key 另存内容，随累计 entry 数及内容增长 | [MapAccumulator](../../bolt/functions/prestosql/aggregates/MapAccumulator.h)、[MapAggregateBase](../../bolt/functions/prestosql/aggregates/MapAggregateBase.h) |
| Presto / Spark 共用 | `multimap_agg` | `MultiMapAccumulator<K>` | key → `ValueList` 的哈希表及每个 key 的全部 values；随键数、值数和内容增长 | [MultiMapAggAggregate](../../bolt/functions/prestosql/aggregates/MultiMapAggAggregate.cpp) |
| Presto / Spark 共用 | `aggregate_map_sum` | `MapSumAccumulator`：`Strings`、map | 字符串 key 的存储和 key → sum 哈希表；随唯一键数及 key 长度增长 | [MapSumAggregate](../../bolt/functions/prestosql/aggregates/MapSumAggregate.cpp) |
| Presto / Spark 共用 | `map_union_sum` | `Accumulator<K,S>` 及 StringView key 特化 | key → sum 哈希表，字符串 key 另保存内容；随唯一键数增长 | [MapUnionSumAggregate](../../bolt/functions/prestosql/aggregates/MapUnionSumAggregate.cpp) |
| Presto / Spark 共用 | `map_union_count` | `F14FastMap<K,int64_t>` | 哈希表元素区及容量，随唯一键数增长 | [MapUnionCountAggregate](../../bolt/functions/prestosql/aggregates/MapUnionCountAggregate.cpp) |
| Presto / Spark 共用 | `map_union_min` / `map_union_max` | `F14FastMap<K,S>` | key → 极值哈希表，随唯一键数增长 | [MapUnionMinMaxAggregates](../../bolt/functions/prestosql/aggregates/MapUnionMinMaxAggregates.cpp) |
| Presto / Spark 共用 | `map_union_avg` | `F14FastMap<K,pair<S,int64_t>>` | key → (sum,count) 哈希表，随唯一键数增长 | [MapUnionAvgAggregate](../../bolt/functions/prestosql/aggregates/MapUnionAvgAggregate.cpp) |
| Presto / Spark 共用 | `reduce_agg` | `ReduceAggAccumulator`，即 `SingleValueAccumulator` | lambda 的当前累计值通过序列化保存；即使 SQL 累计类型为标量，这个实现仍使用行外存储 | [ReduceAgg](../../bolt/functions/prestosql/aggregates/ReduceAgg.cpp)、[SingleValueAccumulator::write](../../bolt/functions/lib/aggregates/SingleValueAccumulator.cpp#L37) |
| Presto / Spark 共用 | `approx_distinct` / `approx_set` / `merge(HLL)` | `HllAccumulator`：SparseHll、DenseHll、模式参数 | sparse entries、dense registers 等行外存储；随基数和精度变化，达到阈值后转 dense，并非保存全部原始值 | [ApproxDistinctAggregate](../../bolt/functions/prestosql/aggregates/ApproxDistinctAggregate.cpp) |
| Presto / Spark 共用 | `approx_most_frequent` | `ApproxMostFrequentStreamSummary` | 容量受参数限制的摘要容器；字符串特化另持有 `Strings`，payload 随保留字符串长度变化 | [ApproxMostFrequentAggregate](../../bolt/functions/prestosql/aggregates/ApproxMostFrequentAggregate.cpp) |
| Presto / Spark 共用 | `approx_percentile` | `KllSketchAccumulator<T>`：KLL、权重缓冲等 | KLL items/levels 和 `largeCountValues_` 等数组；由精度、输入量和权重决定空间，合并时还可能产生临时 sketch | [ApproxPercentileAggregate](../../bolt/functions/prestosql/aggregates/ApproxPercentileAggregate.h) |
| Presto | `percentile`（Hive UDAF 实现） | `Accumulator<T>`：频次 map、`keys_`、`counts_` | 精确频次哈希表及排序缓存，随唯一值数增长；缓存含普通 STL 分配。Presto 入口在 `kSparkCompatible` 为 true 时跳过此函数 | [HiveUDAFPercentileAggregate](../../bolt/functions/prestosql/aggregates/HiveUDAFPercentileAggregate.cpp) |
| Spark | `percentile` | `Accumulator<T>`：频次 map、`keys_`、`counts_`、decimal scale | 精确频次表和普通 STL 排序缓存，随唯一值数增长；decimal 同样需要行外存储 | [PercentileAggregate](../../bolt/functions/sparksql/aggregates/PercentileAggregate.h) |
| Spark | `percentile_approx` | `GKAccumulator<T>`：accuracy、GKSummary | summary 的样本和压缩缓冲；随精度和输入量变化，包含行外存储，源码声明 `accumulatorUsesExternalMemory()` | [PercentileApproxAggregate](../../bolt/functions/sparksql/aggregates/PercentileApproxAggregate.h) |
| Spark | `mode` | adapter 频次 map；复杂类型用 `ComplexTypeAccumulator` | value → frequency 哈希表；字符串保存字节，复杂值用 `AddressableNonNullValueList` 保存序列化内容；随唯一值数和内容增长 | [ModeAggregate](../../bolt/functions/sparksql/aggregates/ModeAggregate.cpp) |
| Spark | `bloom_filter_agg` | `BloomFilterAccumulator`：`BloomFilter<StlAllocator<uint64_t>>` | 位数组位于行外，初始化容量由函数参数及配置决定；有界容量仍属于额外内存 | [BloomFilterAggAggregate](../../bolt/functions/sparksql/aggregates/BloomFilterAggAggregate.cpp) |
| Presto / Spark 共用 | `bit_days_or` | adapter `AccumulatorType`：`vector<int64_t,StlAllocator<int64_t>>` | 按位置 OR 的数组内容位于行外，随需要保留的数组长度增长 | [BitDaysOrAggregate](../../bolt/functions/lib/aggregates/BitDaysOrAggregate.cpp) |

### 不需要 accumulator 行外内存的对照

| 函数 / 重载 | 固定槽中的状态 | 说明 |
| --- | --- | --- |
| `sum`、`avg`：整数、浮点、DECIMAL | 标量和、`SumCount<double>`、`LongDecimalWithOverflowState` 或 Spark `DecimalSum` | decimal 的 sum/count/overflow 也内联；Presto 导出 VARBINARY 或 Spark 导出 ROW 会分配输出空间，但不因此成为变长 accumulator，见 [DecimalAggregate](../../bolt/functions/lib/aggregates/DecimalAggregate.h)、[Spark DecimalSum](../../bolt/functions/sparksql/aggregates/DecimalSumAggregate.h) |
| `count`、`count_if`、`non_null_count`、`checksum`、`bool_and` / `every` / `bool_or`、`bitwise_and_agg` / `bitwise_or_agg` / `bitwise_xor_agg`、Spark `bit_xor`、`max_data_size_for_stats` / `sum_data_size_for_stats` | 一个计数、布尔值、整数或 hash 累计值 | 中间或最终结果的 Vector 分配不属于 accumulator 内存；名字以对应注册入口为准 |
| `variance` / `var_pop` / `var_samp`、`std` / `stddev` / `stddev_pop` / `stddev_samp`、`skewness` / `kurtosis`、`covar_pop` / `covar_samp`、`corr`、`regr_intercept` / `regr_slope` / `regr_count` / `regr_avgy` / `regr_avgx` / `regr_sxy` / `regr_sxx` / `regr_syy` / `regr_r2`、Spark `regr_replacement`、`entropy`、`geometric_mean` | count、mean、moment、sum 等定长数值结构 | 多字段 intermediate ROW 不意味着 accumulator 需要 heap |
| `arbitrary` / `any_value`、`min` / `max`、`first` / `last` 及 Spark ignore-null 变体的内联标量重载；二参数 `min_by` / `max_by` 的 V、C 均内联重载 | `T`、`optional<T>` 或 value + comparison + NULL 标记 | 必须根据实际 C++ 特化判断；不能只按 SQL 类型是否定长判断，尤其是共享 min/max-by 的 `int128_t` |
| Spark `bitmap_construct_agg` / `bitmap_or_agg` | `BitmapAccumulator` 内联 `uint8_t[4096]` | 每组固定槽较大，但没有单独 heap；`isFixedSize()` 为 true，见 [BitmapUtil](../../bolt/functions/sparksql/aggregates/BitmapUtil.h) |

### 对输出与释放的约束

`isFixedSize()` 是实现声明，不能代替对真实存储的审计。当前 Presto 非数值 `first/last` 和 `map_union_count/avg/min/max` 未覆盖基类默认的 true，却持有上表中的行外数据。
反过来，共享二参数 `min_by/max_by` 总是返回 false，但 V、C 都走内联特化时没有额外 payload。
`accumulatorUsesExternalMemory()` 则描述是否使用 Bolt 管理之外的内存，与是否存在行外内存是两个维度，见 [Aggregate 契约](../../bolt/exec/Aggregate.h#L80)。

因此 Tuple 导出要按实际重载确定布局：单值状态导出获选值；list、set、map 导出逻辑元素；sketch 使用对应的导出与 merge 契约。
C++ 容器本体、allocator 和指针不能直接作为跨进程中间结果。固定大小的状态也只有在布局和生命周期兼容时才能复用。

当前未 spill 的普通分组输出在 [GroupingSet::getOutput](../../bolt/exec/GroupingSet.cpp#L785) 中按批 `listRows`、提取结果，未逐批删除已输出行；直到下一次取数发现没有 group，才 `table_->clear()`。
新路径要在一批 Tuple 已拥有所需数据、下游不再依赖原 accumulator 后销毁对应状态；单纯前移 cursor 不会释放 `ValueList`、哈希表或外部 Vector。
还需区分释放变长状态、复用固定行槽和归还整块内存：[RowContainer::eraseRows](../../bolt/exec/RowContainer.cpp#L629) 释放变长字段和聚合状态，将固定行槽加入 free list；[clear](../../bolt/exec/RowContainer.cpp#L1618) 才清理整个行存储。
按批销毁是降低输出期内存的必要步骤，但共享 allocator、块内其他活跃行和下游引用都会影响实际可归还的字节数。

## 合并契约


## 执行路径

### 启用条件

保留 enableTupleAgg、JIT 已开启、无 sortingKeys、mayPushdown 为 false 的约束。
计划生成时检查所有 key、分区表达式、聚合重载和上下游是否支持选定布局及导出、合并路径。
首期排除 DISTINCT。任一条件不满足时，在执行前为该路径选择原有 Vector 实现。

[Aggregate::supportAccumulatorSerde()](../../bolt/exec/Aggregate.h#L269) 默认返回 false，描述可变 accumulator 的序列化与恢复。
直接导出 intermediate value 并合并的路径检查对应 Tuple 能力。需要保存和恢复可变 accumulator 的路径仍要求 supportAccumulatorSerde()。
不能只凭 isFixedSize() 判断能否直接复制。

### addInput

Partial 使用现有 addRawInput / addSingleGroupRawInput。Final 和 Spill merge 按批 pin，定位分组键，
查找或创建目标组，再按行执行该组的聚合更新。全局聚合复用单组入口。拟在 [Aggregate](../../bolt/exec/Aggregate.h) 增加以下接口，示意签名如下。

```cpp
virtual bool supportTupleBasedComputing() const { return false; }

virtual void addIntermediateResultsTuple(
    char** groups,
    const TupleBatchView& input,
    const TupleField& field);

virtual void addSingleGroupIntermediateResultsTuple(
    char* group,
    const TupleBatchView& input,
    const TupleField& field);
```

默认合并方法报未实现错误，仅具体支持的重载开启能力。Tuple raw input 留待后续扩展 addRawInputTuple 和 addSingleGroupRawInputTuple。
批接口负责绑定输入和目标组，JIT 将各函数的单行 merge 内联到同一行循环，避免逐字段虚调用。

TupleBatchView 由读批次持有的 pin 保护，提供按 part 解析的行地址及 heap base。
TupleRowView / TupleStructView 提供 isNullAt、valueAt、structAt、arrayAt、mapAt。
TupleArrayView 提供 size、isNullAt 和按下标读取，TupleMapView 提供 keys 和 values 两个等长视图。
这些只读视图不构造 BaseVector，也不拥有数据。以下示意已绑定字段的 avg 合并。

```cpp
if (!row.isNullAt(avgField)) {
  auto state = row.structAt(avgField);
  auto sum = state.valueAt<double>(0);
  auto count = state.valueAt<int64_t>(1);
  updateNonNullValue(group, count, sum);
}
```

此例假设非空状态的两个子字段均已验证非空。外部输入沿用原函数的字段校验、溢出和空组语义。
跨批保留字符串或嵌套值时，目标组必须复制获选数据或明确接管底层块的生命周期。

### getOutput、Shuffle 与 Spill

1. **封存**。按批将聚合状态导出为 intermediate 字段。固定状态可在布局兼容时复用。若复用不可变 key 块，变长 payload 放入独立 TupleSegment，两个 Segment 按逻辑行号对应，part 边界可不同。若共用 Segment，则将 key 与状态按整行重排。禁止给相同行范围追加第二个 part 引用另一块 heap。
2. **分区**。分区表达式直接读取 key。按分区重排行时同步移动 key 和 payload，重写顶层引用。连续切片满足输出布局时可直接移交。分区复制、导出变长状态和地址转换仍有成本。
3. **传输**。扩展 [TuplesFile](../../bolt/tuple/TuplesFile.cpp) 的版本及 footer，记录递归类型、可空性、布局选项、各 Segment 的块与 part 映射。读取时重建并验证布局和逻辑行数。旧版 BTUPLES1 继续按原格式读取，未知版本拒绝。进程地址不写入文件。
4. **读回**。发布 View 前检查 part 范围、rowHeapSize、引用是否落在本行切片内、集合长度、子区段边界及偏移单调性。所有长度运算检查溢出。格式不合法时拒绝读入。
5. **Spill**。按 key 排序，分批生成有序 Tuple run。跨 run 的相同 key 用同一套 intermediate merge 合并。仅由本地 BufferManager 驱逐并重新 pin 的块沿用本地地址修复流程。
6. **内存仲裁**。输出 cursor 记录已消费的逻辑行。写入完成且读者释放 View 后解除对应 pin。只有 writer、下游及后续 part 均不再引用时才能释放逻辑块。仲裁时优先释放已消费块，再按批 spill，保留当前批所需的 pin 和写出空间。

## 实现顺序与验收

| 阶段 | 范围 | 重点验证 |
| --- | --- | --- |
| 1 | 定长 ROW，先做整数和浮点 sum、avg POC，再扩展 count、variance | 与 Vector 路径对照 NULL、空组、全局聚合、多批次和溢出语义，纯定长状态不申请 heap |
| 2 | ROW 内含 VARCHAR，扩展 first/last、min_by/max_by | 比较失败时跳过值内容，获选值在输入 unpin 后仍有效 |
| 3 | ARRAY、MAP 的标量和字符串子列 | 验证空集合、NULL 元素、重复键、长值和跨 part 合并 |
| 4 | 递归嵌套集合与复杂 sketch | 验证多级 NULL、超大行、损坏 offsets、跨进程读回及强制换址 |

每阶段覆盖 Spark 和 Presto 的实际重载、Partial → Shuffle → Final、Spill 多路归并及内存仲裁。
对照同一输入的 Vector 基线，浮点结果采用原聚合测试的误差规则。
性能测试分别记录导出、传输、读回、merge 耗时、传输字节数和峰值内存。
对比 Tuple、块压缩 Tuple 和 DenseRow 路径，区分解码与计算成本，覆盖小整数、高 NULL 比例、宽 ROW、长数组和分组倾斜。
