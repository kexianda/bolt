# bolt::Tuple 设计评审

评审对象为 [Tuple 设计](1-tuple.md)，结合 [Row-based Aggregation 设计](2-row-based-agg.md) 和 [CompositeRowVector 的现有路径](CompositeRowVector.md)。代码和行号以 `hybrid` 分支的 `8f9c9742` 为准。

## 结论

建议保留分组 null bitmap 算法，优先验证 **Partial Agg → Partitioning → Shuffle → Final Agg** 这条路径。共享行数据有机会减少重复存储、行列转换和逐字段序列化。实际 CPU 和峰值内存收益需要端到端测量。

实现前最需要明确三件事。数据换地址后如何读取？下游仍在读取时谁保证内存有效？现有表达式如何消费新编码？这三项决定了 Tuple 能否安全地跨算子传递。

| 优先级 | 设计问题 | 主要风险 |
| --- | --- | --- |
| P0 | 1. Tuple 的可重定位性 | Spill 或 Shuffle 后引用失效 |
| P0 | 2. View 的内存生命周期 | 悬空指针、内存无法回收 |
| P0 | 3. Vector 编码兼容性 | Spark 分区哈希无法读取 Tuple |
| P1 | 4. 字节寻址与跨块访问 | 读错行、越界或未对齐访问 |
| P1 | 5. Accumulator 的逻辑语义 | Partial 输出与 SQL 语义不一致 |
| P1 | 6. Free flag 的布局约束 | 删除行时覆盖标记 |
| P1 | 7. Row size 的位置 | 复用现有 Spill 格式时截断 payload |
| P2 | 8. Null byte 的优化目标 | 字节距离缩短未必减少 cache miss |
| P2 | 9. Keys 与 payload 分离 | 额外寻址可能抵消局部性收益 |
| P2 | 10. Allocator 的回收粒度 | 少量存活行长期占用整个 heap block |

## P0 · 跨算子的存储和访问约定

### 1. Tuple 必须能在地址变化后恢复引用

[物理布局](1-tuple.md#L15-L31) 和 [内存管理](1-tuple.md#L145-L153) 涉及多个可能持有绝对地址的字段，包括非内联 StringView、复杂类型的行外数据、同 key 链表指针、分离布局的 payload 指针和变长 accumulator 内部引用。

假设 row block 中的 StringView 指向 heap block 内的地址 0x8100。Spill 后重新 pin，heap block 的基址可能从 0x8000 变为 0xA000。字符串此时位于 0xA100，原指针已经失效。跨进程 Shuffle 同样无法沿用发送端地址。现有 [ContainerRow2RowSerde::deserialize()](../../bolt/exec/ContainerRow2RowSerde.cpp#L75-L112) 会修复这些引用，新格式需要明确由谁完成等价工作。

```solution
增加一个抽象 TupleSegment抽象，类似duckdb的TupleDataSegment，持有 从buffer manger分配来的 row block / heap block
增加 TupleDataSegment::Dump() TupleDataSegment::Load() 接口，
Load() 的时候可以选择unswizzle eagliy（默认），或者lazily unswizzle。

对于有 Accumulator 的Row，因为变长的值会被更新，在Dump的时候，增加 heap block是需要整理的，遍历行复制变长部分到一个`readonly` 新的heap block中，才能dump出去。
```


### 2. View 必须持有读取期间所需的内存

[设计将 pin、unpin 和 free 交给算子管理](1-tuple.md#L148)，但 [TupleViewVector](1-tuple.md#L175-L192) 只保存裸指针。下游保留上一批输出时，上游可能已开始下一轮聚合。

现有 [HashAggregation::resetPartialOutputIfNeed()](../../bolt/exec/HashAggregation.cpp#L439-L457) 会调用 [GroupingSet::resetTable()](../../bolt/exec/GroupingSet.cpp#L936-L940) 清空哈希表。[BufferManager::Unpin()](../../bolt/common/memory/bm/BufferManager.cpp#L361-L375) 在最后一个 pin 释放后允许回收驻留块。单独保留 block 的逻辑引用无法保证旧地址继续有效。

建议每个输出批次共享一份 pin 的所有权。

```solution
TupleViewVector 并不持有数据，只是引起 Tuple里的指针， 由 RowVector 内部的 TupleSegment 来保证 row block / heap block 已经pin，且指针已经 unswizzled。
```

### 3. TUPLE_VIEW 需要明确消费者和回退路径

[新编码的接口草案](1-tuple.md#L169-L192) 提供了 valueAt、isNullAt 和 hashValueAt。Spark [分区哈希](../../bolt/functions/sparksql/Hash.cpp#L1177-L1191) 的一条实际路径直接构造 DecodedVector，无法只靠这三个方法读取新编码。

| 现有接口 | 兼容性问题 |
| --- | --- |
| [DecodedVector::decode()](../../bolt/vector/DecodedVector.cpp#L74-L105) | 未识别的 encoding 会报错 |
| [DecodedVector::valueAt()](../../bolt/vector/DecodedVector.h#L192-L196) | 按连续元素寻址，无法直接表达行步长 |
| [DecodedVector::setFlatNulls()](../../bolt/vector/DecodedVector.cpp#L280-L299) | 读取列式连续 bitmap，无法直接复用分散在各行的 null bit |
| [Vector null 约定](../../bolt/common/base/Nulls.h#L38-L52) | Vector 用 0 表示 null，Tuple 用 1 表示 null |

第一阶段建议让分区哈希、Shuffle Writer 和 Final Agg 直接读取 Tuple。遇到不支持的表达式，按需物化所访问的列，同时转换 null bitmap。第二阶段再评估通用 encoding，覆盖 dictionary 包装、选择集和嵌套类型。若修改 DecodedVector 的高频读取路径，需要验证普通列式查询的性能。

## P1 · 布局与逻辑语义

### 4. 按字节寻址，并区分 part 内访问与跨 part 访问

[示例代码](1-tuple.md#L183-L191) 先转换为 T 指针，再用字节偏移作为元素下标，实际地址会额外乘以 sizeof(T)。当行宽为 65 字节、字段偏移为 33 字节时，第二行的 int64_t 应从基址加 98 字节读取，示例会读到基址加 784 字节。

对于单个连续 part 内的定长标量，可用以下方式处理未对齐访问。这里 begin_ 是字节指针，idx 是 part 内已校验的局部行号，offset_ 和 stride_ 均以字节为单位。

```cpp
template <typename T>
T valueAt(vector_size_t idx) const {
  const auto* address =
      begin_ + offset_ + static_cast<size_t>(idx) * stride_;
  return folly::loadUnaligned<T>(address);
}
```

一个 TupleChunk 可能由多个不连续的 TupleChunkPart 组成。例如逻辑行 [0, 300)、[300, 800)、[800, 1024) 分别位于三个 block，逻辑行 300 对应第二个 part 的第 0 行。建议批量扫描时在外层遍历 part，内层按固定步长读取。随机访问通过 part 索引定位。Sort、Join 和 Shuffle 重排后可增加 selection 或行引用映射。

### 5. 区分 accumulator 的物理状态和逻辑输出

[布局将每个 accumulator 视为一个字段](1-tuple.md#L35-L55)，这适用于分配存储空间。向下游暴露该字段时，还需要遵守聚合函数的中间结果语义。

以 [POC 计划支持的 AVG](2-row-based-agg.md#L32-L39) 为例，AVG(BIGINT) 的物理状态为 `SumCount<double>`，Partial 输出为 `ROW(DOUBLE, BIGINT)`，Final 输出为 `DOUBLE`。

全 NULL 分组尤其容易出错。[Spark AVG](../../bolt/functions/sparksql/aggregates/AverageAggregate.cpp#L45-L65) 的 Partial 输出为非空的 (0, 0)，[Presto 使用的基础实现](../../bolt/functions/lib/aggregates/AverageAggregateBase.h#L153-L184) 会把中间 ROW 标为 NULL。直接暴露 accumulator 的 null bit 会丢失这种差异。

建议 TupleMetadata 分别描述物理布局、逻辑 schema、中间状态解释方式和结果转换接口。POC 可以只对 grouping keys 提供 View，由支持 Tuple 的下游直接合并聚合状态。回退到普通 Vector 时仍应遵守对应模式的输出语义。

### 6. Free flag 需要避开空闲链表指针

按[当前复用规则](1-tuple.md#L15-L21)，单个可空、紧凑存储的 BIGINT key 的最优 null byte 在偏移 0，key 从偏移 1 开始。若 free flag 复用该字节，[eraseRows()](../../bolt/exec/RowContainer.cpp#L629-L639) 设置标记后再写入[行首的 nextFree 指针](../../bolt/exec/RowContainer.h#L1059)，会覆盖刚设置的标记。

建议复用 [RowContainer 已有的保护逻辑](../../bolt/exec/RowContainer.cpp#L469-L508)。

- 使用行首空闲链表时，保证行槽足以容纳指针，且 freeFlagByte 大于或等于 sizeof(void*)。
- 没有 key、全为 non-nullable key 或最后一个 bitmap 空间不足时，独立分配控制字节。
- 明确同 key 链表和空闲链表分别在哪些阶段有效。若改为整块回收，需要说明 Window 等逐行释放场景如何处理。

### 7. Row size 的位置影响 Spill 格式兼容性

[布局图](1-tuple.md#L23-L28) 把 row size 放在 payload 前面。现有 [RowFormatInfo](../../bolt/exec/RowContainer.h#L2140-L2154) 在存在变长数据时将 fixRowSize 设为 rowSizeOffset，[序列化路径](../../bolt/exec/ContainerRow2RowSerde.cpp#L20-L28) 只复制此前的固定前缀。直接沿用这套逻辑会漏掉后面的 payload 和 bitmap。

建议分别定义固定区大小、行外数据大小和相邻物理行的步长。若保留现有 serde 回退路径，需维持其前缀约定或显式转换。若采用独立格式，需定义布局版本及读端校验规则。

## P2 · 性能假设与取舍

### 8. 验证字节距离与 cache miss 的关系

按[文档的局部距离算法](1-tuple.md#L60-L134) 枚举插入点及合法空隙，组起始偏移为 0 时得到以下结果。表中只计字段组，不含额外控制信息。

| 字段 | 对齐要求 | 最优 null byte 偏移 | 组大小 |
| --- | ---: | ---: | ---: |
| 1 个 BIGINT | 1 | 0 | 9 |
| 8 个 BIGINT | 1 | 32 | 65 |
| 8 个 8 字节 accumulator | 8 | 31 | 72 |

紧凑布局与文档示例一致。D(b) 衡量字节距离，实际访存还取决于 cache line 边界和行步长。若步长为 65 字节，连续行相对于 64 字节 cache line 的起点会逐行变化。

建议比较集中 bitmap、当前分组算法、优先减少跨 cache line 访问和优先减少行宽四种策略，分别测试顺序扫描、随机分组更新和哈希表探测。可将 [layoutGroup()](../../bolt/exec/RowContainer.cpp#L94-L152) 和 [initializeGroupedLayout()](../../bolt/exec/RowContainer.cpp#L425-L540) 的公共逻辑抽取到 TupleLayout，避免维护两套算法。

### 9. Keys 与 payload 分离应作为可选策略

[分离布局](1-tuple.md#L137-L140) 的收益取决于访问 payload 的频率和额外寻址成本。

| 场景 | 建议先验证的布局 | 原因 |
| --- | --- | --- |
| Sort，宽 payload | 分离 | 比较阶段主要读取 keys |
| Hash Join，低匹配率 | 分离 | 大量 probe 无需读取 payload |
| Hash Join，高匹配率 | 两种都测 | 额外寻址可能增加 cache miss |
| Hash Agg，少量 accumulator | 合并 | 查找 key 后立即更新状态 |
| Hash Agg，宽 accumulator | 两种都测 | 需权衡 key 局部性与状态访问成本 |
| Shuffle | 优先连续搬运 | 减少离散读取和引用修复 |

若 keys 和 payload 定长、按相同顺序分配且行号稳定，可以使用同一行号定位两侧，省去每行一个 payload 指针。

### 10. MonotonicAllocator 需要定义释放粒度

[分配器设计](1-tuple.md#L151-L153) 说明了小字符串的分配方式。影响峰值内存的另一个因素是最后一个引用何时消失。若 100 个 chunk 共享一个 heap block，前 99 个消费完后，最后一个 chunk 仍可能保留整个 block。



## POC 范围与验收

第一阶段建议跑通一条完整路径。

```text
Columnar Input → Partial HashAggregation → TupleChunk
              → Tuple 分区哈希 → Row-based Shuffle
              → TupleChunk → Final HashAggregation → Columnar Output
```

先支持可空的 BIGINT、INTEGER、DOUBLE 等定长 key 和定长 SUM、AVG 状态。合并存放 key 与 payload，传输格式中不保留进程地址。使用专用分区哈希，其他表达式按需物化。覆盖 BufferManager 的 pin、unpin、spill 和重新 pin。第二阶段再引入 VARCHAR key、变长 accumulator、分离布局和通用 Vector encoding。

### 正确性验证

- 将 block 搬到不同基址，验证重新 pin 和 Shuffle 后可独立读取；每个分区的结果与原有路径一致。
- 下游保留旧批次，上游 resetTable 并继续写入。验证旧值不变，释放最后一个 View 后内存可回收。
- 覆盖跨 part 边界、未对齐字段、行重排、NULL key 和筛选后的分区哈希，逐行对比原路径的分区号。
- 分别验证 Spark 和 Presto 的全 NULL、部分 NULL 分组，比较 AVG 的 Partial 中间结果和 Final 结果。
- 若复用空闲链表或旧 serde，覆盖小 key 删除再分配和带变长字段的 payload 往返。

### 性能验证

使用相同输入、分区数和内存预算，对比现有列式路径、CompositeRowVector 和 Tuple。分别记录端到端 CPU 时间、Partial 输出、分区哈希、Shuffle 读写和 Final 合并耗时，以及峰值内存、已 pin 字节数、可回收字节数、LLC misses 和实际复制字节数。

现有 [WideAggregationLayoutBenchmark](../../bolt/exec/benchmarks/WideAggregationLayoutBenchmark.cpp#L94-L108) 使用 singleAggregation()，可用于比较单阶段布局。跨算子收益需要补充 Partial → Shuffle → Final 的端到端 benchmark。

本次评审核对了代码路径，并枚举验证了上述三个布局样例。正确性用例和性能对比是后续验证建议，尚未运行 C++ 测试或 benchmark。
