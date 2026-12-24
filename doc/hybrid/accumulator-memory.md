# Spark / Presto 聚合状态的每组内存

基于 Bolt `61c79916`，用于 [Row-based Aggregation](2-row-based-agg.md) 的 Tuple 布局选型。核心问题是每组只预留 `accumulatorFixedWidthSize()` 字节，是否足以保存整个聚合状态。

| 注册入口 | 固定 | 取决于重载或类型 | 需要额外空间 | 合计 |
| --- | ---: | ---: | ---: | ---: |
| [Presto](../../bolt/functions/prestosql/aggregates/RegisterAggregateFunctions.cpp#L117)（P） | 37 | 8 | 25 | 70 |
| [Spark](../../bolt/functions/sparksql/aggregates/Register.cpp#L72)（S） | 10 | 6 | 8 | 24 |

- 按注册名去掉前缀后去重，别名分开计，同名重载合并。P/S 表示两个入口都注册。Spark 兼容模式下 P 跳过 Hive `percentile`，所以 P 为 69 个，其中额外空间类 24 个。
- 按注册入口归类。Spark 查询若复用 P 的 `count`、`min`、`max` 等实现，查 P 对应行。范围不含第三方 UDAF、窗口函数或 SQL 前端改写出的其他名称。
- 只统计普通聚合持续保留的每组状态，包含由函数对象代管的组数据。分组键、空值及初始化标记、对齐填充、共享配置、临时计算和输出向量另计。
- **固定**表示给定重载后，状态完全放在组行槽位里。**额外**表示实现可能在槽位外持有数据，包括 Bolt allocator、内存池、普通堆和独立向量。空组、短值或容器小容量优化可能暂时没有分配。

## 固定大小

| 入口 | 注册名 | 每组保存的内容 |
| --- | --- | --- |
| P/S | `sum` `avg` | 数值和，平均值还保存计数。Decimal 的宽整数与溢出状态也是定长 |
| P | `count` `count_if` `non_null_count` | 64 位计数 |
| P | `checksum` `max_data_size_for_stats` `sum_data_size_for_stats` | 64 位校验值或大小统计，变长输入也无需保留原值 |
| P | `bitwise_and_agg` `bitwise_or_agg` `bitwise_xor_agg` | 整数 |
| S | `bit_xor` | 整数 |
| P | `bool_and` `bool_or` `every` | 布尔值 |
| P | `entropy` `geometric_mean` | 两个数值，分别保存统计量或对数和与计数 |
| P | `std` `stddev` `stddev_pop` `stddev_samp` `var_pop` `var_samp` `variance` | 计数、均值、二阶中心矩，共 24 B |
| P/S | `skewness` `kurtosis` | 计数与一至四阶统计量，共 40 B |
| P/S | `corr` `covar_samp` | 计数、均值及相关的二阶统计量 |
| P | `covar_pop` `regr_avgx` `regr_avgy` `regr_count` `regr_intercept` `regr_r2` `regr_slope` `regr_sxx` `regr_sxy` `regr_syy` | 各自所需的回归或协方差统计量 |
| S | `regr_replacement` | 三个 double，共 24 B |
| S | `bitmap_construct_agg` `bitmap_or_agg` | 整个位图内联，每组每个聚合 **4096 B** |

可对照 [Avg](../../bolt/functions/lib/aggregates/AverageAggregateBase.h)、[Decimal](../../bolt/functions/lib/aggregates/DecimalAggregate.h)、[方差](../../bolt/functions/prestosql/aggregates/VarianceAggregates.cpp#L47)、[中心矩](../../bolt/functions/lib/aggregates/CentralMomentsAggregatesBase.h#L48)、[回归](../../bolt/functions/prestosql/aggregates/CovarianceAggregates.cpp#L65) 和 [BitmapAccumulator](../../bolt/functions/sparksql/aggregates/BitmapUtil.h#L36)。布局应读取具体实例的宽度与对齐值。即使都是定长，100 万组的一个位图聚合也要约 3.81 GiB。

## 取决于重载或类型

| 入口 | 注册名 | 固定条件 | 需要额外空间的路径 |
| --- | --- | --- | --- |
| P/S | `first` `last` | 直接保存值的分支，如整数、浮点、布尔、Timestamp | 字符串、二进制及复杂类型通过 SingleValueAccumulator 保存一个值 |
| S | `first_ignore_null` `last_ignore_null` | 同 Spark first/last | 同 Spark first/last |
| P | `arbitrary` `any_value` | 直接保存标量的分支 | SingleValueAccumulator 保存一个值 |
| P | `min` `max` | 单参数且直接保存标量 | 单参数字符串或二进制可能外分配，复杂类型保存序列化值。双参数 Top N 即使是整数也使用动态堆 |
| P/S | `min_by` `max_by` | 双参数且值和比较键都满足下述 isNumeric | 任一侧不满足就为该侧使用 SingleValueAccumulator。P 的三参数 Top N 还需要动态堆 |

### 如何判定具体调用

- [Presto first/last](../../bolt/functions/prestosql/aggregates/FirstLastAggregate.cpp#L39)、[Spark first/last](../../bolt/functions/sparksql/aggregates/FirstLastAggregate.cpp#L71) 和 [arbitrary](../../bolt/functions/prestosql/aggregates/ArbitraryAggregate.cpp#L170) 的变长分支使用 [SingleValueAccumulator](../../bolt/functions/lib/aggregates/SingleValueAccumulator.cpp#L37)，通过 ContainerRowSerde 写入 HashStringAllocator。即使只保留一个非空短字符串，也不能套用下条的 12 B 内联规则。
- [min/max](../../bolt/functions/prestosql/aggregates/MinMaxAggregates.cpp#L329) 的 [SingleVarcharAccumulator](../../bolt/functions/lib/aggregates/SingleValueAccumulator.h#L91) 可内联至多 12 B。更长的值需要槽外存储。规划时无法保证所有组的值都短，因此 VARCHAR/VARBINARY 按可能外分配处理。[Top N](../../bolt/functions/prestosql/aggregates/MinMaxAggregates.cpp#L656) 使用带 allocator 的 vector。
- [min_by/max_by 的 isNumeric](../../bolt/functions/lib/aggregates/MinMaxByAggregatesBase.h#L40) 只接受 bool、int8/16/32/64、float、double、Date 和 Timestamp，不含 int128_t。只考虑实际注册支持的组合。双参数直接存值时槽宽为两个值的 sizeof 之和再加 sizeof(bool)。例如 `min_by(BIGINT, DOUBLE)` 为定长，`min_by(VARCHAR, DOUBLE)` 要保留获选字符串，`min_by(BIGINT, VARCHAR)` 要保留比较键。

## 需要额外空间

| 入口 | 注册名 | 槽位外的状态及主要规模因素 |
| --- | --- | --- |
| P | `array_agg` | ValueList 保留输入值，随保留行数和字节数增长 |
| P/S | `collect_list` | P 复用 array_agg 路径，S 按类型使用 vector 或值列表。重复值也占空间 |
| P/S | `collect_set` | 去重集合，取决于不同值数量及内容 |
| P | `set_agg` `set_union` | SetAccumulator，后者对数组元素去重 |
| P | `array_addition` `array_count` | 函数对象维护与组关联的向量，array_count 还使用 ValueList。槽内索引无法独立还原状态 |
| P/S | `bit_days_or` | 动态 int64_t 数组，随位图长度增长 |
| P | `histogram` | 值到出现次数的哈希表 |
| S | `mode` | 频次表，还可能持有字符串或序列化的复杂键 |
| P | `map_agg` `map_union` | MapAccumulator 保存键及对应值 |
| P | `multimap_agg` | 每个键关联值列表，重复键仍可累积多个值 |
| P/S | `aggregate_map_sum` | F14 哈希表及按需保存的字符串 |
| P | `map_union_sum` | 按键保存累加值的哈希表 |
| P | `map_union_avg` `map_union_count` `map_union_min` `map_union_max` | F14FastMap 按键保存统计量，表的存储由 allocator 提供 |
| P | `reduce_agg` | SingleValueAccumulator 保存归约状态，数值状态也走该路径 |
| P | `approx_distinct` `approx_set` `merge` | HyperLogLog 的稀疏或稠密存储，受基数与精度影响 |
| P | `approx_most_frequent` | StreamSummary 的候选项、计数与可能的字符串副本 |
| P | `approx_percentile` | KLL sketch 以及大权重记录 |
| P/S | `percentile` | 精确分位数的频次表和键、计数数组。P 使用 Hive 实现 |
| S | `percentile_approx` | GKSummary 的缓冲区和样本，受精度及输入量影响 |
| S | `bloom_filter_agg` | 动态分配位数组，配置限制容量，位数组仍在槽外 |

可对照 [array_addition](../../bolt/functions/prestosql/aggregates/ArrayAdditionAggregate.cpp#L27)、[array_count](../../bolt/functions/prestosql/aggregates/ArrayCountAggregate.cpp)、[集合](../../bolt/functions/lib/aggregates/SetBaseAggregate.h#L53)、[reduce_agg](../../bolt/functions/prestosql/aggregates/ReduceAgg.cpp)、[HLL](../../bolt/functions/prestosql/aggregates/ApproxDistinctAggregate.cpp#L51)、[GKSummary](../../bolt/functions/sparksql/aggregates/PercentileApproxAggregate.h#L41) 和 [Bloom filter](../../bolt/functions/sparksql/aggregates/BloomFilterAggAggregate.cpp#L41)。

## Tuple 接入时的判断

[Aggregate 接口](../../bolt/exec/Aggregate.h#L72) 的三个信息需要分开看。

| 接口 | 含义 | 使用限制 |
| --- | --- | --- |
| `accumulatorFixedWidthSize()` 和 `accumulatorAlignmentSize()` | 组行中的槽宽和对齐 | 槽内可以只有容器对象、指针或索引 |
| `isFixedSize()` | 声明整个状态是否始终放得进槽位，默认 true | 下表存在声明与实现不一致的情况 |
| `accumulatorUsesExternalMemory()` | 标记 Bolt 内存管理之外的分配，默认 false | 使用 HashStringAllocator 分配的槽外数据也可返回 false |

| 实现 | isFixedSize() | 实际状态 |
| --- | --- | --- |
| P [first/last](../../bolt/functions/prestosql/aggregates/FirstLastAggregate.cpp#L39) 变长分支 | true，继承默认值 | optional 内的 SingleValueAccumulator 引用槽外数据 |
| P [map_union_avg](../../bolt/functions/prestosql/aggregates/MapUnionAvgAggregate.cpp#L29)、[count](../../bolt/functions/prestosql/aggregates/MapUnionCountAggregate.cpp#L26)、[min/max](../../bolt/functions/prestosql/aggregates/MapUnionMinMaxAggregates.cpp#L28) | true，继承默认值 | F14FastMap 可按键数扩容 |
| P/S [双参数 min_by/max_by](../../bolt/functions/lib/aggregates/MinMaxByAggregatesBase.h#L123) | false | 两侧都走直接存值分支时，实际无槽外数据 |

外部内存标志也应结合实现检查。[P percentile](../../bolt/functions/prestosql/aggregates/HiveUDAFPercentileAggregate.cpp#L201) 和 [S percentile_approx](../../bolt/functions/sparksql/aggregates/PercentileApproxAggregate.h#L156) 显式返回 true。[S percentile](../../bolt/functions/sparksql/aggregates/PercentileAggregate.h#L85) 使用普通 std::vector 保存键和计数，未覆盖该标志。

### 算子层额外状态

- [DISTINCT](../../bolt/exec/DistinctAggregations.cpp#L56) 需要去重集合，因此 `count(DISTINCT x)` 即使计数槽只有 8 B，也要为不同的 x 留出空间。P 单独注册的内部函数 [`$internal$count_distinct`](../../bolt/functions/prestosql/aggregates/SetAggregates.cpp#L119) 同样维护集合，未计入普通入口。
- [聚合内 ORDER BY](../../bolt/exec/SortedAggregations.cpp#L174) 走排序聚合路径时要保留输入行及每组行指针。
- [Companion adapter](../../bolt/exec/AggregateCompanionAdapter.cpp#L56) 转发底层聚合的大小和外部内存标志，派生函数名不重复计数。

### 对搬迁与落盘的影响

[RowContainer](../../bolt/exec/RowContainer.cpp#L166) 分别处理可变宽度和 accumulator 序列化能力。[GroupingSet](../../bolt/exec/GroupingSet.cpp#L127) 还会检查外部内存标志。定长、可按字节搬迁、可序列化是三个独立判断。

1. 首批 Tuple 路径可按具体重载放行数值 sum、avg、count 等，校验对齐、对象生命周期和分组键，排除 DISTINCT 和排序聚合。
2. 对保存单值的状态，若改用 Tuple heap，需要让写入、更新和恢复均能定位这个值。现有 HashStringAllocator 的引用不能直接按 Tuple heap 偏移恢复。
3. 对容器、sketch 和函数对象代管的向量，复制槽位会遗漏数据。应按实现验证序列化与恢复，或通过中间结果导出再合并，未验证的路径保留现有实现。
