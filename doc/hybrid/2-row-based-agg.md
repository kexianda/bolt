# Row-based Aggregation Design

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

## 格式选择

采用 DuckDB TupleData 的布局思路。ROW 的字段按固定偏移访问，ARRAY 和 MAP 在 heap 中按子列存放。
Bolt 的变长 ARRAY 对应 DuckDB 的 LIST。针对跨块搬迁，集合内部统一使用相对偏移。

| Final Agg 的访问模式 | Tuple 固定布局 | [DenseRow](../../bolt/row/dense/DenseRow.cpp#L20) |
| --- | --- | --- |
| avg 读取 sum、count | 两次定宽读取，无需 heap | 解析 ROW 标记及变长整数 |
| min_by(V, C) 先读比较键 C | 直接定位 C，胜出后才访问 V 的内容 | V 在前且变长时，需先解析其边界 |
| collect_set 遍历 BIGINT 数组 | 连续定宽元素，可批量处理 | 逐个解析可空变长整数 |
| 小整数、稀疏或大量 NULL 的数据 | 保留定宽槽，可能多传输数据 | 编码紧凑，可能节省网络带宽 |

默认 Shuffle 传输 Tuple 的块切片，可叠加块压缩。DenseRow 保留为带宽敏感场景的对照方案。
现有 [DenseRow API](../../bolt/row/dense/DenseRow.h) 批量还原 RowVector，若要直接计算，仍需另写流式 reader。
本设计不假设任一格式的端到端性能总是更好。

## 合并契约

规划时按实际绑定的聚合函数、重载和执行阶段确定 intermediate type。即使原始输入是标量，Final 输入也可能是 ROW。
各方共享字段顺序、类型、可空性和布局版本。以下为典型重载，Decimal 等其他重载单独绑定。

| 聚合 | 中间值 | 合并操作 |
| --- | --- | --- |
| sum(BIGINT)、count | BIGINT | 合并部分和或计数，count 不能对中间行重新计数 |
| [avg(DOUBLE)](../../bolt/functions/prestosql/aggregates/AverageAggregate.cpp#L52) | ROW(DOUBLE, BIGINT) | 累加 sum、count，仅在最终输出时相除 |
| [variance](../../bolt/functions/prestosql/aggregates/VarianceAggregates.cpp#L566) | ROW(BIGINT, DOUBLE, DOUBLE) | 复用 count、mean、m2 的分组合并公式 |
| [min_by / max_by](../../bolt/functions/prestosql/aggregates/MinMaxByAggregateRegistration.h#L139) | ROW(V, C) | 先比较 C，必要时保留 V 及其 NULL 状态 |
| array_agg、set_agg | ARRAY(T) | 按函数语义追加或去重 |
| map_agg、map_union_sum | MAP(K,V) | 按键合并，沿用原函数的重复键和 NULL 规则 |
| approx_percentile | 包含数组的 ROW | 读取 sketch 的参数和子数组，调用专用 merge |

可变 accumulator 由聚合函数管理，可能持有 allocator、哈希表、指针或外部向量。
导出时按函数的 intermediate 语义写入 Tuple。只有物理布局、初始化标记、NULL 语义及生命周期均兼容时才能复用已有槽。
禁止直接传输 C++ 容器、运行时地址或哈希链。单独的 VARBINARY sketch 仍由对应函数解释。

## Row Block 和 Heap Block

沿用 [Tuple 的分组布局、单行单 heap 约束及块管理](1-tuple.md)。
以下布局对应 [TupleLayout](../../bolt/tuple/TupleLayout.h) 的 `TupleComplexFormat::kNormal`，聚合算子接入按后文分阶段实施。

| 字段 | Row Block 中的表示 | Heap Block 中的表示 |
| --- | --- | --- |
| 定长标量 | 原生定宽槽 | 无 |
| VARCHAR / VARBINARY | StringView，短值内联 | 长值的字节 |
| ROW / STRUCT | 递归内联子布局，保留父级 NULL 位 | 子字段引用的变长数据 |
| ARRAY / MAP | 8 B HeapRef | 一个自包含的集合 payload |

例如同一组同时计算 avg、min_by(VARCHAR, BIGINT) 和 array_agg(BIGINT)，逻辑布局如下。
字段的实际顺序、NULL 位和 padding 由 TupleLayout 决定。

```text
Row Block                                    Heap Block 中该行的连续切片
┌────────────────────────────────┐           ┌───────────────────────────┐
│ key / NULL bits / rowHeapSize  │           │                           │
│ avg     {sum:f64, count:i64}   │           │                           │
│ min_by  {V:StringView, C:i64} ─┼──────────►│ V 的长字符串字节          │
│ array_agg  HeapRef ────────────┼──────────►│ count | flags | bitmap?   │
└────────────────────────────────┘           │ BIGINT[count]             │
                                             └───────────────────────────┘
```

### ROW 与空值

递归创建子布局，子字段相对父槽定位。JIT 将路径上的偏移相加并预绑定各级 NULL 位。
父 ROW 为 NULL 时跳过所有子字段，包括写出、校验引用和重定位。父 ROW 非空且所有子字段为空是另一种合法值。
纯定长 ROW 不占 heap。子布局共享物理行的 heap 和 rowHeapSize，不另建 part 或独立行头。

### 引用与地址基准

```cpp
struct HeapRef {
  uint32_t offset;
  uint32_t size;
};
```

| 位置 | 偏移基准 | 搬迁规则 |
| --- | --- | --- |
| 运行时 Row Block 内的 HeapRef | 当前物理 Segment 的 heap block 首地址 | 重新 pin 只更新 View 的 base，重排到新块时改写 offset |
| 文件或网络中的 HeapRef | 当前 part 的 heap 切片首地址 | 写出减去 heapBlockOffset，读入加上目标切片的 heapBlockOffset |
| 集合内部的子区段 | 所属集合节点起点 | 整个 payload 复制时保持不变 |
| 字符串或变长元素的 offsets 数组 | 当前子列的数据区起点 | 整个子列复制时保持不变 |

Row Block 及其内联 ROW 中的 StringView 继续使用 [现有重定位流程](1-tuple.md#重新-pin-与-unswizzling)。
跨进程传输时也转换为 part 内偏移。集合内部不放原生指针，重新 pin 无需逐元素修复。
运行时读取 HeapRef 使用 `heapBase + ref.offset`，不可再次叠加 part 偏移。

### ARRAY 与 MAP 的集合布局

每个非空集合节点以两个 uint32_t 表示 count 和 flags。NULL 由父级标记，无 payload。
空集合有合法头部且 count 为 0。子列继承元素数，布局按 schema 确定，flags 或子列头标明是否存在 NULL 位图。
位图占 ⌈N / 8⌉ 字节。下图中 N 为当前子列的位置数。

```text
ARRAY(BIGINT)       [count | flags] [bitmap? | padding? | int64[N]]
ARRAY(VARCHAR)      [count | flags] [bitmap? | offsets[N+1] | bytes]
ARRAY(ROW(id,name)) [count | flags] [row bitmap? | child section offsets]
                                    [id column] [name column]
MAP(K,V)            [count | flags | valueSectionOffset] [keys] [values]
```

- 定长子列保留 NULL 对应的槽，按下标直接访问。只有实际地址满足对齐和类型访问要求时才提供连续 typed span，否则使用安全的 unaligned load。
- 变长子列的 offsets 为单调非降的 uint32_t，首项为 0，末项等于数据区长度。NULL 和空值可共享相同的起止偏移，由位图区分。例如三个字符串 hello、abc、banana 的 offsets 为 [0, 5, 8, 14]。
- ARRAY 内的 ROW 按子字段分列。每列保留 N 个位置，父 ROW 为 NULL 时不读取对应子值。子区段表记录各列起点和末尾，按字段序号直接定位。
- MAP 的 keys 和 values 共用 N，按相同下标配对。valueSectionOffset 定位 values，keys 从头部之后开始。键约束、比较和相等语义遵循对应聚合实现。
- 子列本身为 ARRAY 或 MAP 时，用 offsets[N+1] 划分各元素的自包含集合节点，再递归应用上述规则。集合内部的字符串统一使用 offsets 和字节区。

每个物理 Segment 内一行只属于一个 TupleChunkPart，整行行外数据连续且不跨 heap block。
先用宽整数计算整行大小，计入头部、位图、偏移表及 padding。普通块不足时换块，超出标准块的行申请独占大块。
超出 32 位表示范围或分配上限时显式报错，禁止截断、拆行或在已发布部分结果后重新执行整批输入。

## 执行路径与 API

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
