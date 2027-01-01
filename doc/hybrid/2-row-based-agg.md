Row-based Aggregation Design

# 动机和目标
Agg 按行计算更加cache-friendly, Partial Agg -> Project(Partitioning) -> Shuffle -> Final Agg 这条Pipeline上, 目前bolt实现有如下问题：
- 计算的时候，跳行计算，cache miss rate高
- 虽然加了row-based的spill 和 shuffle，但还是有 row-row(partial agg) / row-column(final agg)转换
- agg 算子的getOutput的过程不能及时销毁释放的内存，占用内存
- 对 accumulator(agg function state) 做转换的成本

**定长、自包含且没有 Heap Block 或其他行外存储的 agg state，统一使用原始 bytes 随 Row 一起 Spill / Shuffle，不做序列化。**
这些 accumulator 在计算态和封存态共享完全相同的物理布局。
Partial Agg 输出、Shuffle、Spill 和 Final Agg 输入沿用同一份固定槽字节。封存只将这部分状态转为只读，
无需提取 intermediate value、逐字段转换或调用 accumulator 序列化接口。Final Agg 和 Spill 归并直接读取源槽，更新目标槽。
- 按行计算: 如果input是 row batch(比如目前的final agg)，按行读，按行更新agg function state
- Agg 的getOutput执行时，及时释放内存，不让数据双份积累
- Spill时，不做行列转换，直接按行Spill，按行进行merge
- 支持包括复杂类型在内的所有类型

# 2. 详细设计和实现

## 2.1 按行计算概述

- 如果input是列批次（比如目前的partial agg），沿用现有的按函数批量更新逻辑，按聚合阶段调用 `addRawInput` 或 `addSingleGroupRawInput`

- 如果input是 Row batch（比如shuffle过来的unswizzled Rows）, 把`addIntermediateResults` jit 化， jit把整行的 agg function 拼成一个 函数。 按行一次性更新所有的agg function state。jit 函数可以避免很多计算，比如offset计算，type dispatching，过多函数抽象，还可以减少iCache miss。

- Final Agg 下游若是 partitioning project，那么按行输出，如果是不接受Row格式输入的算子，则仍由 `extractValues` 输出。

- agg function state 的优化。对一些 agg function state (accumulator) 做改进：
   - 核心要点：确保计算时在 Row 里槽的大小和 shuffle/spill是的 StringView或HeapRef 保持一样的大小， Shuffle/Spill的时候不需要调整Row的memory layout。
     若 agg function state 类型是 复杂类型，那么按照 Row 里复杂类型编码
     若 agg function state 是其他的（比如 ），那么
   - 若null flag 可以编码进 state，尽量编码进去，节省空间的同时可以避免访问 null flag。


## 2.2 agg function state 计算时与输出时在Row中的格式

计划阶段为每个聚合选择下列路径，Partial 输出、Shuffle 两端和 Spill 读写端共同使用这份约定。

- **原槽传输**。所有定长、自包含、无行外存储的状态统一走此路径，包括内联标量、统计结构、定长数组和 first/last 的紧凑值与状态字节。
  判断依据是实际状态的存储，而不是封存后的某个值是否需要 heap；持有 allocator 指针、容器元素区或外部索引的状态仍属于按值导出。
  计算时直接按约定布局初始化和更新。封存时冻结源槽，保留其 NULL 表示。分区、排序或回收空闲行需要搬移数据时，
  整槽复制 `accumulatorFixedWidthSize()` 字节，若有独立 NULL 位则同步复制该位。槽内字段不拆分、不重排，不申请 heap。
  随 Row Block 写出和读回原始 bytes，不调用 accumulator 序列化接口。只有整行布局、行顺序和块所有权都满足要求时，才能直接移交 Row Block。

- **StringView**, 如果inline，直接**原槽传输**, 如果有变长部分由HashStringAllocator分配，那么spill或输出的时候复制buffer到heap block，更新row block里指针。
  重新读的时候，指针进行unswizzling操作。

- **按值导出**。含指针、容器元素区或外部索引等行外存储的状态，按绑定的 intermediate type
  导出到 [普通 Row 布局]，由读端按值合并。两种路径可共存于同一行。给 Aggregate 接口加上


### avg(numeric)
例如 `avg(BIGINT)` 的逻辑中间类型仍为 `ROW(DOUBLE, BIGINT)`。内部 Row 直接使用`SumCount<double>`的 16 B 槽。
从建组到读回，`sum` 和 `count` 始终位于槽内偏移 0 和 8，无需创建嵌套 ROW 或为两个子字段分配 NULL 位。

```text
                    0                  8                 16 B
计算态（可写）      |   double sum     |   count + NULL   |
封存态（只读）      |   double sum     |   count + NULL   |
                                         bit 63    NULL
                                         bit 0–62  count
```

这里拟用 `uint64_t` 读写 count 的位模式。空组初始化为 `sum = 0`、计数字段为 `1ULL << 63`。
首次有效更新清除标记，低 63 位保存计数。所有更新和合并在加法前检查结果不超过 `INT64_MAX`。
该编码只用于内部 Row，现有 Vector 边界保留各自的 intermediate 语义。

### avg(DECIMAL)

新的 Row 直接保存 `LongDecimalWithOverflowState` 的计算态布局。`sum` 和 `overflow` 保持原有位宽，
只将 `count` 改为按 `uint64_t` 读写的 `countAndNull`：bit 63 为 NULL 标记，低 63 位保存计数。

| 槽内偏移（B） | 字段 | 宽度（B） | 编码 |
| ---: | --- | ---: | --- |
| 0 | `sum` | 16 | `int128_t` 累计和 |
| 16 | `countAndNull` | 8 | bit 63 为 1 表示 NULL；低 63 位为计数 |
| 24 | `overflow` | 8 | `int64_t` 有符号净溢出次数，不能压缩为布尔标记 |

```cpp
// 新 Row 的状态示意；保证兼容 旧 RowContainer
struct LongDecimalRowState {
  int128_t sum{0};
  uint64_t countAndNull{uint64_t{1} << 63};
  int64_t overflow{0};
};

constexpr uint64_t kDecimalNull = uint64_t{1} << 63;
constexpr uint64_t kDecimalCountMask = kDecimalNull - 1;
```
即时不用的Row-base agg， LongDecimalRowState的改动仍然适配之前RowContainer。

空组初始化为 `sum = 0`、`countAndNull = kDecimalNull`、`overflow = 0`。收到有效输入后清除 NULL 标记，
提取低 63 位计数并加一。合并时跳过 NULL 源状态，先取出两端计数并检查相加结果不超过 `INT64_MAX`，
再沿用宽整数加法合并 `sum` 和 `overflow`，写回不带 NULL 标记的计数。不能直接对 `countAndNull` 整字相加，
最终计算平均值也必须先取出实际计数。读回时校验 NULL 状态的低 63 位为零，非 NULL 状态的计数大于零。
正负输入可能抵消之前的溢出，`overflow` 始终保留原有净溢出次数及最终修正语义。

这三个字段组成自包含的 **32 B 固定槽**，没有指针、外部索引或行外内存，全部位于 Row Block，
不申请 Heap Block，也不分配独立 NULL 位。计算态与封存态共用该布局，Shuffle 和 Spill 随 Row Block
直接写出这 32 B，读回按相同布局访问并直接合并，不调用 accumulator 的 `serialize`、`deserialize` 或
`extractAccumulators`，不需要地址修复。仅旧 RowContainer 路径继续使用现有
`serialize()` / `mergeWith(serialized)`
新 Row 的文件布局独立于旧序列化格式；跨到现有 Vector 或旧 RowContainer 边界时才执行对应转换。

实现时静态断言新状态可平凡复制、大小为 32 B，以及三个字段的偏移为 0、16、24。
状态槽、Row stride 和读回内存满足 `alignof(LongDecimalRowState)`；任意未对齐文件切片使用 `memcpy`
或 unaligned load，不能直接强转为状态指针。文件元数据绑定状态布局 ID、版本、对齐和字节序，
原槽传输要求读写端使用相同约定，并检查块长度及校验信息。
该约定用于采用 `LongDecimalWithOverflowState` 的重载；Spark `DecimalSum` 的布局不因此改变。

### first/last 的紧凑状态字节

拟用值槽加一个 `uint8_t flags` 替换 first/last 的 `std::optional`，计算态和封存态共同遵循以下状态编码。
bit 7 表示 agg state 为 NULL，即尚未记录输入；bit 0 为 `valueIsNull`，表示已记录的值为 SQL NULL。
其余六位保留并置零。这里的 agg NULL 是空状态标记，不等于最终 SQL 结果是否为 NULL。

| 逻辑状态 | bit 7：aggIsNull | bit 0：valueIsNull | flags | 最终结果 |
| --- | ---: | ---: | --- | --- |
| 尚未记录输入 | 1 | 0 | `0x80` | NULL |
| 已记录 NULL | 0 | 1 | `0x01` | NULL |
| 已记录非 NULL 值 | 0 | 0 | `0x00` | value |

初始化时将值槽清零、flags 设为 `0x80`。first 仅在目标 aggIsNull 时接收源状态；last 对每个已记录的源状态进行替换。
Spill / Shuffle 合并都跳过 aggIsNull 的源状态，已记录 NULL 的源状态仍参与不忽略 NULL 的 first/last 合并。
Spark 不忽略 NULL 时，`first([NULL, 7])` 保持 `0x01`；`last([7, NULL])` 将状态替换为 `0x01`。
ignore-null 版本及当前 Presto first/last 跳过 NULL 输入和已记录 NULL 的源状态。
最终输出在 aggIsNull 或 valueIsNull 时返回 NULL，只有 flags 为 `0x00` 时才读取 value。
外部 Spark intermediate 仍为 `ROW(value, valueSet)`，其中 `valueSet = !aggIsNull`，由边界适配保留原契约。

紧凑 Row 槽按 `@0 value[sizeof(T)] @sizeof(T) flags[1]` 编址，槽宽为 `sizeof(T) + 1`。
例如 BIGINT 从当前 optional 的 16 B 改为 9 B，INTEGER 为 5 B，int128 为 17 B。
普通 C++ `struct { T value; uint8_t flags; }` 仍可能有尾部 padding，不能以其 `sizeof` 作为紧凑槽宽。
可使用以下字节存储结构及类型化访问器，或直接通过 Row 槽偏移访问；标量用 `memcpy` / unaligned load/store，
不从未对齐地址构造 `T*`。槽间与整行对齐仍按 RowLayout 计算，9 B 槽宽不保证整行恰好减少 7 B。

```cpp
template <typename T>
struct FirstLastRowState {
  uint8_t valueBytes[sizeof(T)]{};
  uint8_t flags{0x80};
};
```

字符串和复杂值的可写状态同样去掉 optional：保留 `SingleValueAccumulator` 与 flags，按安全访问方式管理对象生命周期。
只有状态为已记录非 NULL 时才读取或释放其有效内容。替换为 NULL 或空状态前先释放旧的行外内容。
封存时将获选值导出为 StringView 或 HeapRef，并保留同一 flags；它们仍有行外数据，不能传输可写状态中的指针。
NULL 和空状态不产生 heap 内容。新 Row first/last 的 `needsNullBit()` 返回 false，判空、更新与提取均读取 flags。

### min/max-by-N 的等宽计算态与封存态

拟将 min/max-by-N 的 Queue 本体移到行外 RuntimeState，在固定行中使用
`union { RuntimeState* runtime; HeapRef frozen; }`。C++ union 不能包含引用成员，因此不能使用 `Queue&`。
在当前 64 位 ABI 下，指针和 HeapRef 均为 8 B，计算态与封存态共享同一个 **16 B 固定槽**。

| 槽内偏移（B） | 计算态 | 封存态 |
| ---: | --- | --- |
| 0 | `n`，8 B | `n`，8 B |
| 8 | `RuntimeState*`，8 B | `HeapRef{offset,size}`，8 B |

```cpp
union MinMaxByNStorage {
  MinMaxByNRuntimeState* runtime;
  HeapRef frozen;
};

struct MinMaxByNRowState {
  int64_t n{0};
  MinMaxByNStorage storage;
};
```

RuntimeState 持有 Queue、allocator 关联及字符串或复杂类型特化的 ValueSet 等资源。
表中的 16 B 只计行内槽，Queue 本体、元素数组和变长内容仍计入行外内存及仲裁预算。
计算态通过指针更新候选堆；封存态的一个 HeapRef 引用完整的 `ARRAY(ROW(comparison, value))`，
包含候选数量、对应的比较键和值、value NULL 信息以及递归变长内容，不写 Queue、allocator 或进程指针。
外部 intermediate 边界仍转换为原有 n 与候选数组契约。

Row 批次或 Segment 元数据标记 union 当前为计算态还是封存态，同一批次使用统一阶段；若允许逐行混合，须增加逐行 tag。
空状态沿用聚合 NULL 信息，不能仅凭指针或 HeapRef 是否为零判空。读回校验 n、候选数量不超过 n、集合边界及 NULL 编码，
再将候选成对插入目标组的 RuntimeState，保持原比较、tie 和 value NULL 语义。

首期向独立输出 Row 写入候选 heap 数据和 HeapRef，成功后才释放不再需要的源 RuntimeState；失败时保留源状态供清理。
若后续原地覆盖 union，须先保存运行时资源指针，确认计算态已结束，再释放资源并切换有效成员，禁止重复销毁。
计算态的 destroy 释放 RuntimeState 及其资源；封存态仅由输出批次管理 row/heap block，不按指针销毁。
等宽只统一固定槽尺寸，仍需执行候选数据封存及指针到 HeapRef 的转换；封存后两块数据才直接随 Row Spill / Shuffle。

### array_agg、collect_list、collect_set 的等宽状态槽

拟将这些集合聚合的可写容器本体移到行外，在新 Row 固定槽内用运行时指针与 HeapRef 共用 union。
C++ union 不允许引用成员，因此 `union { ValueList&; HeapRef ref; }` 的设计意图使用指针实现：

```cpp
union ArrayAccumulatorStorage {
  ValueList* list;
  HeapRef ref;
};

union CollectionAccumulatorStorage {
  CollectionRuntimeState* runtime;
  HeapRef ref;
};
```

`array_agg` 的 ArrayAccumulator 和使用 ValueList 的 collect_list 可以直接使用第一种形式。
Spark 定长标量 collect_list 保留其 typed vector，或后续统一为 ValueList，均由第二种形式指向行外容器。
collect_set 当前不是 ArrayAccumulator / ValueList，而是 SetAccumulator：RuntimeState 必须保留去重集合、
字符串或复杂值存储及 NULL 信息，不能用只追加的 ValueList 代替去重状态；封存时才导出唯一元素数组。

在当前 64 位 ABI 下，两种 union 槽宽均为 **8 B**，计算态和封存态等宽。
计算态保存 ValueList 或 RuntimeState 指针，封存态保存引用整个 ARRAY 节点的 HeapRef。
容器本体、容量及元素内容仍占行外内存，须计入内存统计；缩减的是 Row 内固定槽，不代表总内存同等减少。
独立 NULL 信息沿用具体重载的需求，union 中的指针或 offset 为零不作为聚合判空条件。

array_agg 保留重复值和 NULL 元素；Spark collect_list 保留重复并忽略顶层 NULL；collect_set 在计算和读回 merge
时执行去重，并沿用具体注册重载的 NULL 规则。全部封存为 ARRAY，包含元素数、必要 NULL 位图、元素列及递归变长数据。
空数组仍有合法节点头，不能与 NULL 数组混淆。读回后 list 追加元素，set 将唯一元素插入目标去重集合。
这些状态有 heap 数据，仍需将容器元素写入连续 heap 并把指针替换为 HeapRef，封存完成后才直接随 Row Spill / Shuffle。

union 的有效成员由批次或 Segment 阶段元数据标记，复用 min/max-by-N 的阶段管理。
首期生成独立输出 Row，写入 heap 数据和 ref，成功后释放不再需要的源容器；失败时保留源状态供清理。
计算态由聚合算子释放容器和元素资源，封存态由输出批次管理 row/heap block。
在原地切换或清理路径中先保存运行时指针，再切换成员，保证资源仅释放一次；进程指针不写入文件。


### 计算态与封存布局对照

下表按具体重载列出 `accumulatorFixedWidthSize()` 对应的字节数。偏移和宽度均以 B 为单位，布局从槽首地址开始.
封存列描述目标设计。“原槽”表示保留左侧全部字节，具体重载通过下文合并契约的检查后启用。其余行按值导出。`HeapRef` 占 8 B，记录相对 heap block 首地址的偏移和字节数。
内联 ROW 递归使用子字段的槽和 NULL 位。集合内部按子列编码，嵌套内容也在该集合节点内。

| 函数族 | SQL 类型示例 | Accumulator 类名或 C++ 类型 | 固定槽中的状态（Memory Layout） | 槽宽（B） | 封存后的 Row Block | 封存后的 Heap Block | 读回合并 |
| --- | --- | --- | --- | ---: | --- | --- | --- |
| bool_and / bool_or | BOOLEAN | `bool` | `@0 bool[1]` | 1 | 原槽 1 B | 无 | 按函数执行逻辑 AND 或 OR |
| count | 任意输入或 `*` | `int64_t` | `@0 count[8]` | 8 | 原槽 8 B，永不为 NULL | 无 | 累加计数 |
| count_if | BOOLEAN | `int64_t` | `@0 count[8]` | 8 | 原槽 8 B，永不为 NULL | 无 | 累加计数 |
| sum | BIGINT | `int64_t` | `@0 sum[8]` | 8 | 原槽 8 B | 无 | 累加和，沿用溢出检查 |
| sum | REAL、DOUBLE | `double` | `@0 sum[8]` | 8 | 原槽 8 B | 无 | 累加和 |
| avg | SMALLINT、INTEGER、BIGINT、REAL、DOUBLE | [`SumCount<double>`](../../bolt/functions/lib/aggregates/AverageAggregateBase.h)<br>内部 Row 用 `count` 的 bit 63 标记 NULL，低 63 位存计数 | `@0 sum[8] @8 count[8]` | 16 | 原槽 16 B，无独立 NULL 位 | 无 | 跳过空状态，累加 sum 和 count，检查计数溢出 |
| Presto sum / avg | DECIMAL | [`LongDecimalWithOverflowState`](../../bolt/functions/lib/aggregates/DecimalAggregate.h)<br>新 Row：`count` 的 bit 63 为 null flag（1 = NULL），低 63 位保存计数，无独立 NULL 位 | `@0 sum[16] @16 countAndNull[8] @24 overflow[8]` | 32 | 原槽 32 B，无独立 NULL 位 | 无 | 跳过 NULL 源槽，合并宽整数、低 63 位计数及净溢出次数 |
| Spark avg | DECIMAL | [`LongDecimalWithOverflowState`](../../bolt/functions/lib/aggregates/DecimalAggregate.h)<br>新 Row：`count` 的 bit 63 为 null flag（1 = NULL），低 63 位保存计数，无独立 NULL 位 | `@0 sum[16] @16 countAndNull[8] @24 overflow[8]` | 32 | 原槽 32 B，无独立 NULL 位 | 无 | 跳过 NULL 源槽，合并和、低 63 位计数及净溢出次数，沿用原溢出处理 |
| Spark sum | DECIMAL | [`DecimalSum`](../../bolt/functions/sparksql/aggregates/DecimalSumAggregate.h) | `@0 sum[16] @16 overflow[8] @24 isEmpty[1] @25 padding[7]` | 32 | 原槽 32 B | 无 | 区分空组与溢出后合并 |
| variance / stddev | DOUBLE | [`VarianceAccumulator`](../../bolt/functions/prestosql/aggregates/VarianceAggregates.cpp) | `@0 count[8] @8 mean[8] @16 m2[8]` | 24 | 原槽 24 B | 无 | 按样本量合并均值和二阶矩 |
| skewness / kurtosis | DOUBLE | [`CentralMomentsAccumulator`](../../bolt/functions/lib/aggregates/CentralMomentsAggregatesBase.h) | `@0 count[8] @8 m1[8] @16 m2[8] @24 m3[8] @32 m4[8]` | 40 | 原槽 40 B | 无 | 合并一至四阶统计量 |
| Presto covar_pop / covar_samp | DOUBLE, DOUBLE | [`CovarAccumulator`](../../bolt/functions/prestosql/aggregates/CovarianceAggregates.cpp) | `@0 count[8] @8 meanX[8] @16 meanY[8] @24 c2[8]` | 32 | 原槽 32 B | 无 | 合并计数、均值和协方差等统计量 |
| Presto regr_intercept / regr_slope | DOUBLE, DOUBLE | [`RegrAccumulator`](../../bolt/functions/prestosql/aggregates/CovarianceAggregates.cpp) | `@0 count[8] @8 meanX[8] @16 meanY[8] @24 c2[8] @32 m2X[8]` | 40 | 原槽 40 B | 无 | 合并计数、均值和协方差等统计量 |
| Presto corr | DOUBLE, DOUBLE | [`CorrAccumulator`](../../bolt/functions/prestosql/aggregates/CovarianceAggregates.cpp) | `@0 count[8] @8 meanX[8] @16 meanY[8] @24 c2[8] @32 m2X[8] @40 m2Y[8]` | 48 | 原槽 48 B | 无 | 合并计数、均值和协方差等统计量 |
| Spark bitmap_construct_agg | BIGINT | [`BitmapAccumulator`](../../bolt/functions/sparksql/aggregates/BitmapUtil.h) | `@0 bitmap[4096]`，位图全部内联 | 4096 | 原槽 4096 B | 无 | 直接对 4096 B 位图按位 OR |
| Spark bitmap_or_agg | VARBINARY | [`BitmapAccumulator`](../../bolt/functions/sparksql/aggregates/BitmapUtil.h) | `@0 bitmap[4096]`，位图全部内联 | 4096 | 原槽 4096 B | 无 | 直接对 4096 B 位图按位 OR |
| min / max | INTEGER | `int32_t` | `@0 value[4]` | 4 | 原槽 4 B | 无 | 比较后保留极值 |
| min / max | BIGINT | `int64_t` | `@0 value[8]` | 8 | 原槽 8 B | 无 | 比较后保留极值 |
| min / max | DOUBLE | `double` | `@0 value[8]` | 8 | 原槽 8 B | 无 | 比较后保留极值 |
| min / max | VARCHAR、VARBINARY | [`SingleVarcharAccumulator`](../../bolt/functions/lib/aggregates/SingleValueAccumulator.h) | `@0 size[4] @4 prefix[4] @8 inlineTail/ptr[8]` | 16 | StringView | 仅非内联字节 | 比较后复制获选值 |
| min / max | ARRAY(BIGINT) | [`SingleValueAccumulator`](../../bolt/functions/lib/aggregates/SingleValueAccumulator.h) | `@0 header*[8] @8 position*[8]` | 16 | HeapRef | 数组节点 | 比较后保留极值 |
| min / max | ROW(BIGINT, VARCHAR) | [`SingleValueAccumulator`](../../bolt/functions/lib/aggregates/SingleValueAccumulator.h) | `@0 header*[8] @8 position*[8]` | 16 | 内联 ROW | 非内联字符串字节 | 比较后保留极值 |
| arbitrary / any_value | INTEGER | `int32_t` | `@0 value[4]` | 4 | 原槽 4 B | 无 | 保留获选值 |
| arbitrary / any_value | BIGINT | `int64_t` | `@0 value[8]` | 8 | 原槽 8 B | 无 | 保留获选值 |
| arbitrary / any_value | DOUBLE | `double` | `@0 value[8]` | 8 | 原槽 8 B | 无 | 保留获选值 |
| arbitrary / any_value | VARCHAR、VARBINARY | [`SingleValueAccumulator`](../../bolt/functions/lib/aggregates/SingleValueAccumulator.h) | `@0 header*[8] @8 position*[8]` | 16 | StringView | 非内联字节 | 保留获选值 |
| arbitrary / any_value | ARRAY(BIGINT) | [`SingleValueAccumulator`](../../bolt/functions/lib/aggregates/SingleValueAccumulator.h) | `@0 header*[8] @8 position*[8]` | 16 | HeapRef | 数组节点 | 保留获选值 |
| arbitrary / any_value | ROW(BIGINT, VARCHAR) | [`SingleValueAccumulator`](../../bolt/functions/lib/aggregates/SingleValueAccumulator.h) | `@0 header*[8] @8 position*[8]` | 16 | 内联 ROW | 非内联字符串字节 | 保留获选值 |
| reduce_agg | 累计类型 BIGINT | [`ReduceAggAccumulator`](../../bolt/functions/prestosql/aggregates/ReduceAgg.cpp#L40)（`SingleValueAccumulator`） | `@0 header*[8] @8 position*[8]` | 16 | BIGINT | 无 | 调用 combine |
| Presto first / last | BIGINT | 当前 `std::optional<int64_t>`；拟改 `FirstLastRowState<int64_t>` | 当前 `value[8] + engaged[1] + padding[7]`；拟改 `@0 value[8] @8 flags[1]`，bit 7 = aggIsNull，bit 0 = valueIsNull | 16 → 9 | 原槽 9 B，无独立 NULL 位 | 无 | 跳过空状态和 NULL 值，first 保留首个有效值，last 替换为最后有效值 |
| Presto first / last | VARCHAR | 当前 `std::optional<SingleValueAccumulator>`；拟去掉 optional，增加 flags | 当前 24 B；拟保留 `SingleValueAccumulator` 和 1 B flags，bit 7 = aggIsNull，bit 0 = valueIsNull | 24 → 17 | StringView[16] + flags[1]，无独立 NULL 位 | 非内联字节；空状态和 NULL 无 heap | 按 flags 判空，比较到达顺序后复制获选值 |
| Presto first / last | ARRAY(BIGINT) | 当前 `std::optional<SingleValueAccumulator>`；拟去掉 optional，增加 flags | 当前 24 B；拟保留 `SingleValueAccumulator` 和 1 B flags，bit 7 = aggIsNull，bit 0 = valueIsNull | 24 → 17 | HeapRef[8] + flags[1]，无独立 NULL 位 | 数组节点；空状态和 NULL 无 heap | 跳过空状态和 NULL，复制获选数组 |
| Spark first / last | BIGINT | 当前 `std::optional<int64_t>`；拟改 `FirstLastRowState<int64_t>` | 当前 `value[8] + engaged[1] + padding[7]`；拟改 `@0 value[8] @8 flags[1]`，bit 7 = aggIsNull，bit 0 = valueIsNull | 16 → 9 | 原槽 9 B，无独立 NULL 位 | 无 | 跳过空源槽；不忽略 NULL 时保留已记录 NULL，ignore-null 时跳过 NULL |
| Spark first / last | VARCHAR | 当前 `std::optional<SingleValueAccumulator>`；拟去掉 optional，增加 flags | 当前 24 B；拟保留 `SingleValueAccumulator` 和 1 B flags，bit 7 = aggIsNull，bit 0 = valueIsNull | 24 → 17 | StringView[16] + flags[1]，无独立 NULL 位 | 非内联字节；空状态和 NULL 无 heap | 按 flags 区分空与已记录 NULL，复制获选字符串并管理旧值释放 |
| Spark first / last | ARRAY(BIGINT) | 当前 `std::optional<SingleValueAccumulator>`；拟去掉 optional，增加 flags | 当前 24 B；拟保留 `SingleValueAccumulator` 和 1 B flags，bit 7 = aggIsNull，bit 0 = valueIsNull | 24 → 17 | HeapRef[8] + flags[1]，无独立 NULL 位 | 数组节点；空状态和 NULL 无 heap | 按 flags 保留 Spark NULL 语义，复制获选数组并管理旧值释放 |
| min_by / max_by | BIGINT, BIGINT | [`int64_t + int64_t + bool`](../../bolt/functions/lib/aggregates/MinMaxByAggregatesBase.h) | `@0 value[8] @8 comparison[8] @16 valueIsNull[1]` | 17 | 原槽 17 B | 无 | 比较 comparison，获选时复制 value 和 valueIsNull |
| min_by / max_by | BIGINT, VARCHAR | [`int64_t + SingleValueAccumulator + bool`](../../bolt/functions/lib/aggregates/MinMaxByAggregatesBase.h) | `@0 value[8] @8 comparison[16] @24 valueIsNull[1]` | 25 | 内联 ROW(BIGINT, StringView) | 非内联字符串字节 | 先比较第二个参数，获选后复制第一个参数 |
| min_by / max_by | VARCHAR, BIGINT | [`SingleValueAccumulator + int64_t + bool`](../../bolt/functions/lib/aggregates/MinMaxByAggregatesBase.h) | `@0 value[16] @16 comparison[8] @24 valueIsNull[1]` | 25 | 内联 ROW(StringView, BIGINT) | 非内联字符串字节 | 先比较第二个参数，获选后复制第一个参数 |
| min_by / max_by | VARCHAR, VARCHAR | [`SingleValueAccumulator + SingleValueAccumulator + bool`](../../bolt/functions/lib/aggregates/MinMaxByAggregatesBase.h) | `@0 value[16] @16 comparison[16] @32 valueIsNull[1]` | 33 | 内联 ROW(StringView, StringView) | 非内联字符串字节 | 先比较第二个参数，获选后复制第一个参数 |
| min_by / max_by | ARRAY(BIGINT), BIGINT | [`SingleValueAccumulator + int64_t + bool`](../../bolt/functions/lib/aggregates/MinMaxByAggregatesBase.h) | `@0 value[16] @16 comparison[8] @24 valueIsNull[1]` | 25 | 内联 ROW(HeapRef, BIGINT) | 数组节点 | 先比较第二个参数，获选后复制第一个参数 |
| min / max | BIGINT, n | [`MinMaxNAccumulator<int64_t, Compare>`](../../bolt/functions/prestosql/aggregates/MinMaxAggregates.cpp) | `@0 n[8] @8 heapValues[32]` | 40 | n 和一个 HeapRef | 候选值数组 | 校验 n，更新有界堆 |
| min_by / max_by | BIGINT, BIGINT, n | 当前 [`MinMaxByNAccumulator<int64_t, int64_t, Compare>`](../../bolt/functions/prestosql/aggregates/MinMaxByAggregates.h)；拟改 `MinMaxByNRowState` | 当前 `n[8] + topPairs[40]`；拟改 `@0 n[8] @8 union{RuntimeState*, HeapRef}[8]` | 48 → 16 | `@0 n[8] @8 HeapRef[8]`，与计算态等宽 | 完整候选集合 `ARRAY(ROW(comparison, value))`，含 value NULL 信息 | 校验 n 和候选数量，成对合并到目标 RuntimeState 的 Queue |
| min_by / max_by | VARCHAR, BIGINT, n | 当前 [`MinMaxByNStringViewAccumulator<StringView, int64_t, Compare>`](../../bolt/functions/prestosql/aggregates/MinMaxByAggregates.h)；拟将 Queue 和 ValueSet 移入 RuntimeState | 当前 `n[8] + topPairs[40] + valueSet[8]`；拟改 `@0 n[8] @8 union{RuntimeState*, HeapRef}[8]` | 56 → 16 | `@0 n[8] @8 HeapRef[8]`，与计算态等宽 | 完整候选集合及字符串 value 字节，保留 value NULL 信息 | 成对入堆，获选字符串复制到目标 RuntimeState 并管理释放 |
| min_by / max_by | BIGINT, VARCHAR, n | 当前 [`MinMaxByNStringViewAccumulator<int64_t, StringView, Compare>`](../../bolt/functions/prestosql/aggregates/MinMaxByAggregates.h)；拟将 Queue 和 ValueSet 移入 RuntimeState | 当前 `n[8] + topPairs[40] + valueSet[8]`；拟改 `@0 n[8] @8 union{RuntimeState*, HeapRef}[8]` | 56 → 16 | `@0 n[8] @8 HeapRef[8]`，与计算态等宽 | 完整候选集合及字符串 comparison 字节，保留 value NULL 信息 | 校验 n，按字符串 comparison 成对入堆并接管或复制获选内容 |
| min_by / max_by | ARRAY(BIGINT), BIGINT, n | 当前 [`MinMaxByNComplexTypeAccumulator<int64_t, Compare>`](../../bolt/functions/prestosql/aggregates/MinMaxByAggregates.h)；拟将 Queue 和 ValueSet 移入 RuntimeState | 当前 `n[8] + topPairs[40] + valueSet[8]`；拟改 `@0 n[8] @8 union{RuntimeState*, HeapRef}[8]` | 56 → 16 | `@0 n[8] @8 HeapRef[8]`，与计算态等宽 | 完整候选集合及递归数组 value，保留 value NULL 信息 | 校验候选边界，成对入堆，复制获选复杂值并管理释放 |
| array_agg、Presto collect_list | BIGINT | [`ArrayAccumulator`](../../bolt/functions/prestosql/aggregates/ArrayAggAggregate.cpp)；拟将容器移到行外 | 当前 `@0 elements:ValueList[72]`；拟改 `@0 union{ValueList* 或 RuntimeState*, HeapRef}[8]` | 72 → 8 | HeapRef[8]，与计算态等宽；容器指针不落盘 | 头部、可选 NULL 位图、BIGINT 元素列 | 按到达顺序追加 |
| array_agg、Presto collect_list | VARCHAR | [`ArrayAccumulator`](../../bolt/functions/prestosql/aggregates/ArrayAggAggregate.cpp)；拟将容器移到行外 | 当前 `@0 elements:ValueList[72]`；拟改 `@0 union{ValueList* 或 RuntimeState*, HeapRef}[8]` | 72 → 8 | HeapRef[8]，与计算态等宽；容器指针不落盘 | 头部、可选 NULL 位图、字符串偏移表和字节区 | 按到达顺序追加 |
| array_agg、Presto collect_list | ARRAY(BIGINT) | [`ArrayAccumulator`](../../bolt/functions/prestosql/aggregates/ArrayAggAggregate.cpp)；拟将容器移到行外 | 当前 `@0 elements:ValueList[72]`；拟改 `@0 union{ValueList* 或 RuntimeState*, HeapRef}[8]` | 72 → 8 | HeapRef[8]，与计算态等宽；容器指针不落盘 | 头部、可选 NULL 位图、子数组偏移表和数组节点 | 按到达顺序追加 |
| Spark collect_list | BIGINT | [`TypedCollectListAggregate<int64_t>::AccumulatorType`](../../bolt/functions/sparksql/aggregates/CollectListAggregate.cpp)；拟将容器移到行外 | 当前 `@0 allocator*[8] @8 begin*[8] @16 end*[8] @24 capacityEnd*[8]`，即带 StlAllocator 的 vector 本体；拟改 `@0 union{ValueList* 或 RuntimeState*, HeapRef}[8]` | 32 → 8 | HeapRef[8]，与计算态等宽；容器指针不落盘 | BIGINT 元素列及数组头 | 按到达顺序追加 |
| Spark collect_list | VARCHAR | [`StringValueListCollectListAggregate<Varchar>::AccumulatorType`](../../bolt/functions/sparksql/aggregates/CollectListAggregate.cpp)；拟将容器移到行外 | 当前 `@0 elements:ValueList[72]`；拟改 `@0 union{ValueList* 或 RuntimeState*, HeapRef}[8]` | 72 → 8 | HeapRef[8]，与计算态等宽；容器指针不落盘 | 头部、偏移表和字节区 | 按到达顺序追加 |
| Spark collect_list | VARBINARY | [`StringValueListCollectListAggregate<Varbinary>::AccumulatorType`](../../bolt/functions/sparksql/aggregates/CollectListAggregate.cpp)；拟将容器移到行外 | 当前 `@0 elements:ValueList[72]`；拟改 `@0 union{ValueList* 或 RuntimeState*, HeapRef}[8]` | 72 → 8 | HeapRef[8]，与计算态等宽；容器指针不落盘 | 头部、偏移表和字节区 | 按到达顺序追加 |
| Spark collect_list | ARRAY(BIGINT) | [`CollectListAggregate::AccumulatorType`](../../bolt/functions/sparksql/aggregates/CollectListAggregate.cpp)；拟将容器移到行外 | 当前 `@0 elements:ValueList[72]`；拟改 `@0 union{ValueList* 或 RuntimeState*, HeapRef}[8]` | 72 → 8 | HeapRef[8]，与计算态等宽；容器指针不落盘 | 头部、子数组偏移表和数组节点 | 按到达顺序追加 |
| array_count | ARRAY(BIGINT) | [`ArrayAccumulator`](../../bolt/functions/prestosql/aggregates/ArrayCountAggregate.cpp) | `@0 elements:ValueList[72]` | 72 | ARRAY 的 HeapRef | 按位置累计的数组，不写组索引 | 校验长度后逐位置合并 |
| bit_days_or | ARRAY(BIGINT) | [`BitDaysOrAggregate::AccumulatorType`](../../bolt/functions/lib/aggregates/BitDaysOrAggregate.cpp) | `@0 allocator*[8] @8 begin*[8] @16 end*[8] @24 capacityEnd*[8]`，即带 StlAllocator 的 vector 本体 | 32 | ARRAY 的 HeapRef | BIGINT 元素列及数组头 | 逐位置 OR |
| array_addition | ARRAY(BIGINT) | [`ArrayAccumulator`](../../bolt/functions/prestosql/aggregates/ArrayAdditionAggregate.cpp) | `@0 size[4] @4 index[4] @8 initialized[1] @9 padding[3]`，实际数组由聚合对象持有 | 12 | ARRAY 的 HeapRef | 累计值数组，不写组索引 | 校验长度后逐位置累加 |
| collect_set | 元素 BIGINT | [`SetAccumulator<int64_t>`](../../bolt/exec/SetAccumulator.h)；拟将去重集合及元素资源移入 RuntimeState | 当前 `@0 nullIndex[8] @8 uniqueValues[48]`；拟改 `@0 union{RuntimeState*, HeapRef}[8]` | 56 → 8 | HeapRef[8]，与计算态等宽；集合指针不落盘 | 唯一元素及其 NULL 信息 | 按原 NULL 规则插入目标 RuntimeState 的去重集合，跨来源去重 |
| set_agg、set_union、内部 count_distinct | 元素 BIGINT | [`SetAccumulator<int64_t>`](../../bolt/exec/SetAccumulator.h) | `@0 nullIndex[8] @8 uniqueValues[48]` | 56 | ARRAY 的 HeapRef | 唯一元素及其 NULL 信息 | 插入目标集合，跨来源去重 |
| collect_set | 元素 VARCHAR | [`StringViewSetAccumulator`](../../bolt/exec/SetAccumulator.h)；拟将去重集合及元素资源移入 RuntimeState | 当前 `@0 nullIndex[8] @8 uniqueValues[40] @48 strings[32]`；拟改 `@0 union{RuntimeState*, HeapRef}[8]` | 80 → 8 | HeapRef[8]，与计算态等宽；集合指针不落盘 | 唯一元素及其 NULL 信息 | 按原 NULL 规则插入目标 RuntimeState 的去重集合，跨来源去重 |
| set_agg、set_union、内部 count_distinct | 元素 VARCHAR | [`StringViewSetAccumulator`](../../bolt/exec/SetAccumulator.h) | `@0 nullIndex[8] @8 uniqueValues[40] @48 strings[32]` | 80 | ARRAY 的 HeapRef | 唯一元素及其 NULL 信息 | 插入目标集合，跨来源去重 |
| collect_set | 元素 ARRAY(BIGINT) | [`ComplexTypeSetAccumulator`](../../bolt/exec/SetAccumulator.h)；拟将去重集合及元素资源移入 RuntimeState | 当前 `@0 nullIndex[8] @8 uniqueValues[48] @56 values[32]`；拟改 `@0 union{RuntimeState*, HeapRef}[8]` | 88 → 8 | HeapRef[8]，与计算态等宽；集合指针不落盘 | 唯一元素及其 NULL 信息 | 按原 NULL 规则插入目标 RuntimeState 的去重集合，跨来源去重 |
| set_agg、set_union、内部 count_distinct | 元素 ARRAY(BIGINT) | [`ComplexTypeSetAccumulator`](../../bolt/exec/SetAccumulator.h) | `@0 nullIndex[8] @8 uniqueValues[48] @56 values[32]` | 88 | ARRAY 的 HeapRef | 唯一元素及其 NULL 信息 | 插入目标集合，跨来源去重 |
| histogram | BIGINT | [`Accumulator<int64_t>`](../../bolt/functions/prestosql/aggregates/HistogramAggregate.cpp) | `@0 values[48]` | 48 | MAP 的 HeapRef | 值列及对应的频次列 | 按值累加频次 |
| histogram | VARCHAR | [`StringViewAccumulator`](../../bolt/functions/prestosql/aggregates/HistogramAggregate.cpp) | `@0 values[40] @40 strings[32]` | 72 | MAP 的 HeapRef | 值列及对应的频次列 | 按值累加频次 |
| Spark mode | BIGINT | [`ModeAggregate<int64_t>::AccumulatorType`](../../bolt/functions/sparksql/aggregates/ModeAggregate.cpp) | `@0 values[48]` | 48 | MAP 的 HeapRef | 值列及对应的频次列 | 按值累加频次 |
| Spark mode | VARCHAR | [`StringModeAggregate::AccumulatorType`](../../bolt/functions/sparksql/aggregates/ModeAggregate.cpp) | `@0 values[40] @40 strings[32]` | 72 | MAP 的 HeapRef | 值列及对应的频次列 | 按值累加频次 |
| Spark mode | ARRAY(BIGINT) | [`ComplexTypeAccumulator`](../../bolt/functions/sparksql/aggregates/ModeAggregate.cpp) | `@0 values[48] @48 serializedValues[32]` | 80 | MAP 的 HeapRef | 值列及对应的频次列 | 按值累加频次 |
| map_agg / map_union | 键 BIGINT | [`MapAccumulator<int64_t>`](../../bolt/functions/prestosql/aggregates/MapAccumulator.h) | `@0 keys[48] @48 values:ValueList[72]` | 120 | MAP 的 HeapRef | 键列和值列 | 沿用原重载的重复键规则 |
| map_agg / map_union | 键 VARCHAR | [`StringViewMapAccumulator`](../../bolt/functions/prestosql/aggregates/MapAccumulator.h) | `@0 keys[40] @40 values:ValueList[72] @112 strings[32]` | 144 | MAP 的 HeapRef | 键列和值列 | 沿用原重载的重复键规则 |
| map_agg / map_union | 键 ARRAY(BIGINT) | [`ComplexTypeMapAccumulator`](../../bolt/functions/prestosql/aggregates/MapAccumulator.h) | `@0 keys[48] @48 values:ValueList[72] @120 serializedKeys[32]` | 152 | MAP 的 HeapRef | 键列和值列 | 沿用原重载的重复键规则 |
| multimap_agg | 键 BIGINT | [`MultiMapAccumulator<int64_t>`](../../bolt/functions/prestosql/aggregates/MultiMapAggAggregate.cpp) | `@0 keys[40] @40 stringKeys[32]` | 72 | MAP 的 HeapRef | 键列和每键对应的值数组 | 按键追加值 |
| multimap_agg | 键 VARCHAR | [`MultiMapAccumulator<StringView>`](../../bolt/functions/prestosql/aggregates/MultiMapAggAggregate.cpp) | `@0 keys[40] @40 stringKeys[32]` | 72 | MAP 的 HeapRef | 键列和每键对应的值数组 | 按键追加值 |
| multimap_agg | 键 ARRAY(BIGINT) | [`ComplexTypeMultiMapAccumulator`](../../bolt/functions/prestosql/aggregates/MultiMapAggAggregate.cpp) | `@0 keys[48] @48 stringKeys[32] @80 serializedKeys[32]` | 112 | MAP 的 HeapRef | 键列和每键对应的值数组 | 按键追加值 |
| map_union_count | MAP(BIGINT, BIGINT) | [`MapUnionCountAggregate<int64_t, int64_t>::Accumulator`](../../bolt/functions/prestosql/aggregates/MapUnionCountAggregate.cpp) | `@0 F14FastMap[48]` | 48 | MAP 的 HeapRef | 键列和累计值列 | 按键累加计数 |
| map_union_min/max | MAP(BIGINT, BIGINT) | [`MapUnionMinMaxAggregate<int64_t, int64_t>::Accumulator`](../../bolt/functions/prestosql/aggregates/MapUnionMinMaxAggregates.cpp) | `@0 F14FastMap[48]` | 48 | MAP 的 HeapRef | 键列和累计值列 | 按键取极值 |
| map_union_sum | MAP(BIGINT, BIGINT) | [`Accumulator<int64_t, int64_t>`](../../bolt/functions/prestosql/aggregates/MapUnionSumAggregate.cpp) | `@0 F14FastMap[48]` | 48 | MAP 的 HeapRef | 键列和累计值列 | 按键累加 |
| map_union_avg | MAP(BIGINT, BIGINT) | [`MapUnionAvgAggregate<int64_t, int64_t>::Accumulator`](../../bolt/functions/prestosql/aggregates/MapUnionAvgAggregate.cpp) | `@0 F14FastMap[40]`，每键存 sum/count 对 | 40 | 内联 ROW，含两个 HeapRef | 键到和的 MAP，与键一一对应的计数数组 | 按键合并和与计数 |
| map_union_sum | MAP(VARCHAR, BIGINT) | [`StringViewAccumulator<int64_t>`](../../bolt/functions/prestosql/aggregates/MapUnionSumAggregate.cpp) | `@0 sums[40] @40 Strings[32]` | 72 | MAP 的 HeapRef | 字符串键列和累计值列 | 按键累加 |
| aggregate_map_sum | MAP(VARCHAR, BIGINT) | [`MapSumAccumulator`](../../bolt/functions/prestosql/aggregates/MapSumAggregate.cpp) | `@0 Strings[32] @32 map[40]` | 72 | MAP 的 HeapRef | 字符串键列和累计值列 | 按键累加 |
| Presto Hive percentile | BIGINT | [`Accumulator<int64_t>`](../../bolt/functions/prestosql/aggregates/HiveUDAFPercentileAggregate.cpp) | `@0 countMap[48] @48 keys[24] @72 counts[24] @96 sort[1] @97 padding[7]` | 104 | 内联 ROW，含两个 HeapRef | 频次 MAP 和分位点数组 | 校验分位点，合并频次 |
| Spark percentile | BIGINT | [`Accumulator<int64_t>`](../../bolt/functions/sparksql/aggregates/PercentileAggregate.h) | `@0 countMap[56] @56 keys[24] @80 counts[24] @104 padding[8] @112 powerOfScale[16] @128 sort[1] @129 padding[15]` | 144 | 内联 ROW，含数组标记和三个 HeapRef | 分位点、值、频次三个数组 | 校验参数和数组长度，合并频次 |
| approx_most_frequent | 候选值 BIGINT | [`Accumulator<int64_t>`](../../bolt/functions/prestosql/aggregates/ApproxMostFrequentAggregate.cpp) | `@0 summary[264]` | 264 | 内联 ROW，含参数和两个 HeapRef | 候选值数组和计数数组 | 合并有界摘要 |
| approx_most_frequent | 候选值 VARCHAR | [`Accumulator<StringView>`](../../bolt/functions/prestosql/aggregates/ApproxMostFrequentAggregate.cpp) | `@0 summary[256] @256 allocator[8] @264 strings[32]` | 296 | 内联 ROW，含参数和两个 HeapRef | 候选值数组和计数数组 | 合并有界摘要 |
| approx_percentile | DOUBLE | [`KllSketchAccumulator<double>`](../../bolt/functions/prestosql/aggregates/ApproxPercentileAggregate.h) | `@0 k[2] @2 padding[6] @8 allocator*[8] @16 sketch[120] @136 largeCountValues[32]` | 168 | 内联 ROW，含参数、极值和集合引用 | 分位点、KLL 元素及层级数组 | 校验参数，合并 KLL |
| Spark percentile_approx | BIGINT | [`GKAccumulator<int64_t>`](../../bolt/functions/sparksql/aggregates/PercentileApproxAggregate.h) | `@0 accuracy[4] @4 padding[4] @8 allocator*[8] @16 summary[240]` | 256 | 内联 ROW，含参数、HeapRef 和 StringView | 分位点数组及 GK 摘要的非内联字节 | 校验精度，合并 GK |
| approx_distinct / approx_set | BIGINT | [`HllAccumulator`](../../bolt/functions/prestosql/aggregates/ApproxDistinctAggregate.cpp) | `@0 isSparse[1] @1 indexBitLength[1] @2 padding[6] @8 sparseHll[40] @48 denseHll[112]` | 160 | 二进制中间值的 StringView | 编码后的非内联字节 | 合并 HLL 寄存器 |
| merge | HyperLogLog | [`HllAccumulator`](../../bolt/functions/prestosql/aggregates/ApproxDistinctAggregate.cpp) | `@0 isSparse[1] @1 indexBitLength[1] @2 padding[6] @8 sparseHll[40] @48 denseHll[112]` | 160 | 二进制中间值的 StringView | 编码后的非内联字节 | 合并 HLL 寄存器 |
| Spark bloom_filter_agg | BIGINT | [`BloomFilterAccumulator`](../../bolt/functions/sparksql/aggregates/BloomFilterAggAggregate.cpp) | `@0 bloomFilter[32]`，位数组另计 | 32 | VARBINARY 的 StringView | 序列化的过滤器 | 校验参数，合并位数组 |

[ValueList](../../bolt/functions/lib/aggregates/ValueList.h) 的 72 B 可进一步展开为
`@0 nullsBegin[8] @8 nullsCurrent[16] @24 dataBegin[8] @32 dataCurrent[16] @48 size[4] @52 bytes[4] @56 lastNulls[8] @64 aggregatedArraySize[4] @68 aggregatedArrayIndex[4]`。
两个 16 B 的游标都是 [HashStringAllocator::Position](../../bolt/common/memory/HashStringAllocator.h#L167)。
[二参数 min_by/max_by](../../bolt/functions/lib/aggregates/MinMaxByAggregatesBase.h#L118) 按三个字段宽度之和分配，
所以 17 B 的槽不会在槽内补齐到 24 B。下一个槽的起点由它自己的对齐要求决定。

一个核心要点是：把 agg function state的fixed size 和 封存在Row的大小保持一致。这样，spill/shuffle都不需要调整row的大小。整体进行spill和shuffle。
比如 minmaxByN的 agg function state可以设计为
```cpp
struct MinMaxByNState {
    union {
        Queue& q;
        HeapRef ref;
    };
};
```

以 2.1.1 的 Spark 查询为例，x 和 y 均为 BIGINT。第一行封存时只有 collect_list 需要转换。
假设数组起点距 heap block 首地址 64 B，下面省略行头、数组 NULL 位和槽间填充。

```text
计算态      [SumCount 16 B: 30.0, 2] [RuntimeState* 8 B] ──► 7, 8
                     │ 原槽                  │ 按值导出
封存态      [SumCount 16 B: 30.0, 2] [HeapRef{64, 20}]    rowHeapSize = 20
Heap Block  [64, 68) count=2   [68, 76) 7                [76, 84) 8
```

两个非空元素只需 4 B 头部和 16 B 数据。空数组仍写头部，NULL 数组只置 NULL 位，不占 heap。
写文件时按 [RowsFile 的偏移约定](1-row.md#序列化) 转换引用。读回后可直接遍历元素，无需重建来源组的容器。


### Spill

**分组 Hash Agg 在输入期发生 Spill 后，输出阶段采用 Sort Merge Agg。** 每次回收内存时，把表中各组的
中间状态按分组键排成有序序列（run）并写出。后续输入仍可在新表上做 Hash Agg。输入结束后，
按 key 多路归并所有 run，每次只维护一个可写目标组。若直到输出期才首次 Spill，组已经计算完毕，只需保存和读回剩余组。

| 触发时机 | 写出内容 | 读回方式 |
| --- | --- | --- |
| 输入期 [`kAggregateInput`](../../bolt/exec/GroupingSet.cpp#L1115) | 当前表中所有组的中间状态。沿用一个逻辑分区，每次可产生多个有序 run | [`noMoreInput()`](../../bolt/exec/GroupingSet.cpp#L222) 将剩余非空表也写成 run，再按相同 key 合并 |
| 输出期首次回收 [`kAggregateOutput`](../../bolt/exec/HashAggregation.cpp#L760) | 从 `resultIterator_` 指向的下一个组开始，按遍历顺序写出未消费的后缀 | 顺序读回，每组输出一次，省去[排序](../../bolt/exec/Spiller.cpp#L796)和跨组归并 |

沿用 Bolt 的 Spill 启用条件和回收时机。建表前检查所有聚合是否支持封存和读回合并，任一重载不支持时整组走原路径。
新路径直接在 Row 上写入、比较和合并，去掉
[`getOutputWithSpill`](../../bolt/exec/GroupingSet.cpp#L1210) 的临时 RowContainer 和
[`copyKeyAndUpdateGroups`](../../bolt/exec/GroupingSet.cpp#L1356) 中逐函数构造的中间 Vector。
下文的分批读写和归并接口为拟新增设计。

#### 输入期生成有序 run

1. **冻结当前表**。在输入批次之间暂停更新，按排序工作区预算依次收集一批逻辑行号。每批按完整的
   `GROUP BY` 键稳定排序，形成一个独立 run。只排序行号，比较时 pin 对应的 key 块。
   写出时按同一排列读取 key 和 payload，两个 Segment 的 part 边界可以不同。多个独立排序的批次不能直接拼成一个 run。
2. **按排序结果封存**。按目标字节数将一个 run 切成多批完整的行，批次边界可以落在同一个 key 内。
   定长、自包含的槽连同可选 NULL 位按原样搬移。例如 `SumCount<double>` 始终占 16 B，保留 count 高位，
   不构造 `ROW(sum, count)`。有行外数据的槽按 `purpose = Spill` 准备并写入，长字符串和集合随行写入 Heap Block。
   例如 `collect_list` 的 8 B 槽写入 `HeapRef`，运行时容器指针留在源组。排序可能复制整行，原槽无需序列化。
3. **提交并释放**。写完一个 run 的数据和元数据后才将它加入可读列表。`GroupingSet` 销毁已提交且仍归自己所有的源状态，
   在最后一个引用释放后回收源块。整张表写完后释放哈希索引和剩余内存，再接收新输入。
   写失败或取消时停止发布，清理临时文件并销毁尚未释放的状态，已提交的组不能再次写出。

保留现有的[自适应 bypass](../../bolt/exec/GroupingSet.cpp#L1164)。分组基数高时，后续输入可以跳过
哈希查找，每条输入独立产生一行中间状态。因此同一 run 内也可能有多个相同 key，只有一个 run 时仍需检查相邻行。

#### run 的存储与读取

一个 run 对应一个有序输入流。执行层记录 Spill 类型、run 生成序号、分组键比较规则及[合并契约](#合并契约)。
流内每批记录行数、数据长度和 part 范围，按 [RowsFile 的偏移约定](1-row.md#序列化) 写入 Row Block 和对应的
Heap Block 切片。文件中的长字符串和 `HeapRef` 都相对所属 part 的 heap 切片定位。读回时检查边界，
恢复非内联 `StringView` 和块内 `HeapRef`，集合内部的偏移表保持不变。

当前 [`RowsFile::read`](../../bolt/row/RowsFile.cpp#L377) 读取整个 Segment。拟复用其批内编码，增加按批追加和顺序读取能力。
执行层为每个 run 实现一个 [`MergeStream`](../../bolt/exec/TreeOfLosers.h#L49) 游标，只持有当前批及受预算限制的预读数据。
游标用逻辑行号定位，比较和合并期间持有对应的 pin，消费完一批即可释放。
BufferManager 单独驱逐已封存的块时，仅需[重新 pin 并修复引用](1-row.md#重新-pin-与-unswizzling)，
不会生成新 run 或触发聚合。含运行时指针的可写状态在封存前保持 pin。

#### 多路归并与按行聚合

复用 [`TreeOfLosers`](../../bolt/exec/Spill.cpp#L449) 选择最小 key 的输入流。run 内排序、流间比较和
同组判断共用分组键语义，比较结果为零当且仅当哈希聚合判为同组，覆盖 NULL、NaN、正负零和复合键。
相同 key 优先取较早生成的 run，run 内保持原顺序，避免改变本地 first/last 和列表追加的先后次序。
run 序号只用于选择输入流，不参与同组判断。

使用 [`next()`](../../bolt/exec/TreeOfLosers.h#L131) 逐行取出最小值，与当前组持有的 key 比较。
这样能同时处理同一路和不同路的重复 key，无需为每行记录下一行是否相等。以下为一次 `getOutput` 的伪代码，
`merge` 和 `active` 保留到下一次调用。

```cpp
while (auto* stream = merge.next()) {
  const auto row = stream->current();  // 本次 pop 前有效
  if (active && !sameGroup(active->key(), row)) {
    emitAndRelease(active, output);    // 输出接管完整组，清空 active
  }
  if (!active) {
    active = newGroupWithOwnedKey(row);
  }
  mergeRow(*active, row);
  stream->pop();
  if (output.full()) {
    return output;                     // 下一组的首行已并入 active
  }
}
if (active) {
  emitAndRelease(active, output);       // 所有流结束，最后一组只输出一次
}
return output;
```

`mergeRow` 复用 Final Agg 的单行 JIT 合并逻辑。原槽通过 `mergeAccumulator` 更新目标槽，按值导出的字段直接遍历
Row 视图。目标组在 `pop()` 前复制需要保留的 key 和变长值，不能留存输入批次的地址。换批、换 part 和切换输入流
都不结束当前组。只在 key 改变或所有流结束时输出完整组，输出批次的字节阈值在组边界检查。
Partial 按 Partial 语义封存中间状态，Final / Single 才提取最终值。

例如两个 run 中的 `avg` 槽如下，括号表示槽内的 sum 和 count。即使 R1 的两条 A 分属两批，
也要等读到 B 才结束 A，得到 `(100, 4)`，Final 输出 `25`。

```text
R0    A(30, 2)                 C(9, 1)
R1    A(60, 1)  A(10, 1)       B(8, 1)
归并  A(30, 2)  A(60, 1)  A(10, 1)  B(8, 1)  C(9, 1)
```

#### 输出期回收与内存上限

输出期首次 Spill 沿用上述封存和分批存储，跳过排序。写入成功后将输出游标切换到文件首批，已交给下游的行不再写出。
读回时，若封存布局和输出语义一致，直接移交批次。否则逐组从只读槽生成所需输出，必须使用可写状态的函数
先将该行合入空组再提取结果，不能把 `HeapRef` 当作容器指针。已经进入有序归并的算子继续推进原游标，
不再对尚未合完的组执行 `kAggregateOutput`。

输入期预留排序行号、封存临时空间和写缓冲的预算，保证触发回收时仍能写出一批。
归并前为当前组和输出批预留内存，再按每路输入批、预读和解压空间的开销及可用文件描述符决定归并路数 K。
多路归并至少要能同时读取两路并写出一批，预算不足时先取消预读、缩小批次，仍不足则报告资源不足。
run 过多时按生成顺序将相邻的至多 K 路归并成更长的 run，中间轮只重排已封存的行并修复引用，
最后一轮才合并聚合状态。新 run 提交后再删除对应的旧文件。限制 K 能控制输入缓冲的峰值，
单个超大组的 `collect_list` 等可写状态仍需单独计入内存预算，超过可用内存且无法回收时按现有内存限制报错。


### Shuffle


# 3. 接口设计和实现
## 3.1 Aggregate & agg function state（TAccumulator）
###  3.1.1 NULL 位
拟在 `Aggregate` 中新增以下接口，由具体重载决定是否需要在行上分配独立 NULL 位。
```cpp
virtual bool needsNullBit() const {
  return true;
}
```


### 3.1.2 extractValue
**按值导出**， 需要给`Aggregate`添加
 ```cpp
  virtual extractValues(char* rowBlock, int32_t numGroups, char* heapBlockResult);
  virtual extractAccumulators(char* rowBlock, int32_t numGroups, char* heapBlockResult);
 ```
 把 agg function state的值转成 由Row heap block的内存，分别处理 partial results / final results。


## 3.2 行列混合计算的接口

**保留普通 `RowVector` 作为批次接口，每个 `RowViewVector` 只描述如何读取封存 Row 中的一列。**
[CompositeRowVector](CompositeRowVector.md) 在 Partial 输出时既保留行内 key，又提取一份 key 列。
新路径中，key 和聚合状态都只存一份。分区计算直接读 key，Shuffle 和 Final Agg 直接读整行。
只有需要普通列向量的消费者才触发列物化。

以 `GROUP BY k`、计算 `avg(x), collect_list(y)` 的 Partial 输出为例，分区 Project 增加 PID 后的结构如下。

```text
RowVector                              共享同一批封存 Row
  childAt(0)  FlatVector<int32_t>  PID    新计算的列
  childAt(1)  RowViewVector        k   ──► key Segment     columns[0]
  childAt(2)  RowViewVector        avg ──► payload Segment accumulators[0]  16 B
  childAt(3)  RowViewVector        list ─► payload Segment columns[0]        8 B HeapRef
```

这里列号是投影后的逻辑位置。两个 Segment 也可以合并为一个，物理字段由布局绑定决定。
PID 只用于分区，不写入聚合行。投影、调换列顺序和重复引用 key 都不复制 key 的值。

### 3.2.1 视图接口

首期拟在 `bolt_row` 中实现 `row::RowViewVector`，继承 [LazyVector](../../bolt/vector/LazyVector.h#L135)，
沿用 `LAZY` 编码和现有的 `RowVector::childAt()`。同一列的相邻值相距 `rowStride`，NULL 位也分散在各行，
不能将首个槽地址当作 [DecodedVector 所需的连续 FLAT 缓冲区](../../bolt/vector/DecodedVector.cpp#L310)。
下面是拟新增的接口，省略构造函数和校验代码。

```cpp
class RowViewVector final : public LazyVector {
 public:
  static std::shared_ptr<RowViewVector> create(
      memory::MemoryPool* pool,
      std::shared_ptr<const RowBatchView> batch,
      column_index_t channel);

  const RowBatchView& batch() const;
  column_index_t channel() const;
  bool isNullAt(vector_size_t i) const override;
  bool mayHaveNulls() const override;

  template <typename T>
  T valueAt(vector_size_t i) const;
  RowStructView structAt(vector_size_t i) const;
  RowArrayView arrayAt(vector_size_t i) const;
  RowMapView mapAt(vector_size_t i) const;

  VectorPtr slice(vector_size_t offset, vector_size_t length) const override;
  bool isWritable() const override { return false; }

 private:
  std::shared_ptr<const RowBatchView> batch_;
  column_index_t channel_;
};

std::optional<RowBatchView> tryBindRows(
    const RowVector& input,
    std::span<const column_index_t> channels);
```

- **批次与列**。`RowBatchView` 共享一份只读批次资源，包含布局、各 Segment 的 part 范围及 pin、逻辑行映射和列绑定表。
  `channel` 索引这张表，绑定项含逻辑类型、Segment、普通字段或原槽、物理序号及读取规则。
  `type()`、`size()` 分别返回逻辑列类型和当前视图行数。child 不分配值数组、NULL 位图或逐行指针数组。
- **直接读列**。在未加载的视图上，`isNullAt(i)` 判断逻辑值是否为 NULL，`mayHaveNulls()` 根据绑定保守回答，不触发加载。
  非空后用 `valueAt<T>(i)` 按值读标量，允许非对齐加载。`StringView` 的长内容和嵌套视图借用已 pin 的内存。
  普通 ROW 逐层检查父级 NULL，ARRAY、MAP 复用 [RowColumnView](../../bolt/row/RowSegment.h#L57) 访问元素、键和值。
- **直接读行**。算子每批调用一次 `tryBindRows`，只检查请求的列。要求这些 child 均为未物化的视图，引用同一批次、
  相同逻辑行映射，且物理布局与消费端兼容。成功时返回按请求顺序投影的批视图，内部共享原有 pin。
  父行有额外 NULL、列被替换、映射不一致或存在未支持的字典包装时返回 `nullopt`，走普通列路径。
  不能仅凭某个 child 是视图就透传整行。

例如分区 Project 可以在进入表达式求值前按批选择读取路径。下面的 `keyChannels` 是输入列号，
`hashRowKeys` 和 `hashVectorKeys` 表示同一分区算法的两种输入方式。

```cpp
const column_index_t keyChannels[] = {0};
if (auto keys = row::tryBindRows(*input, keyChannels)) {
  hashRowKeys(*keys, selectedRows, seed, partitions);
} else {
  hashVectorKeys(*input, keyChannels, selectedRows, seed, partitions);
}
```

行路径在批次入口绑定读取器。单列算子也可以用 `child->as<row::RowViewVector>()` 检查具体类型，
在未加载时直接调用 `isNullAt(i)` 和 `valueAt<T>(i)`。仅检查 `isLazy()` 无法区分 Row 视图与普通延迟加载列。

#### 行定位和生命周期

逻辑行号 `i` 先经切片或筛选映射为源行号，再在相应 Segment 中定位 part。连续输入只记起点和长度，
筛选、重排或重复行共享一份索引。各 Segment 的 part 边界可以不同。设 `j` 为 part 内行号，则

```cpp
const char* row = pin.rows() + j * layout.rowStride;
const char* slot = row + field.offset;
```

普通字段从 `layout.columns` 取偏移，原槽从 `layout.accumulators` 取偏移。
`HeapRef` 用 `pin.heapBase() + ref.offset` 解析。按行扫描时，以各 Segment 下一处 part 边界切分连续区间，
每个区间只绑定一次基址、步长和 NULL 掩码，行循环内无需逐列查找 part 或做类型转换。

发布前由生产者完成封存、校验和 [pinPart](../../bolt/row/RowSegment.cpp#L342)。同一批的列共享 pin，
即使父 RowVector 先释放，单独保留的 child 或 slice 仍可读。最后一个批视图或 loader 释放后才能解除相关 pin。
借出的字符串和集合视图不得越过该生命周期。长时间保留少量行时可将所需列复制到独立向量，释放对原批次的引用。
只发布封存态，计算态 union 中的 RuntimeState 指针不能作为 HeapRef 暴露。

#### 逻辑值与原槽

列接口遵循 SQL 类型，原槽只通过已验证布局的批视图供合并和传输使用。例如 `avg(BIGINT)` 的 child 类型为
`ROW(DOUBLE, BIGINT)`，底层是 16 B 的 `SumCount<double>`。`structAt(i)` 按绑定读取 sum 并屏蔽 count 的最高位。
空源槽在 Presto 中表现为 NULL，在 Spark 中表现为非空的 `(0, 0)`。Final Agg 则直接按 2.2 的规则合并原槽。
需要特殊解释的槽由执行层绑定可独立存活的只读解码规则，不能捕获生产算子的裸指针，也不把这些规则写入 RowMetadata。
未提供所需逻辑读法的重载在规划时回退，不能把原槽强转成普通 ROW。

#### 物化边界和算子接入

1. **分区 Project**。在 [EvalCtx 加载字段](../../bolt/expression/EvalCtx.cpp#L316) 和
   [HashFunctionEvaluator 解码列](../../bolt/functions/sparksql/Hash.cpp#L1149) 之前识别支持的分区表达式。
   绑定 key 视图，按原算法、seed、参数顺序和 NULL 规则逐行计算 PID。只为 PID 分配普通列。

2. **Shuffle 和 Final Agg**。Writer 单独读 PID，对其余列调用 `tryBindRows`，核对完整输出字段映射后按分区搬移行。
   Reader 在校验和地址修复后重建视图。Final 按批绑定 key 与聚合状态，进入后文的 `addInput` 行循环。

3. **普通列表达式**。通过 [VectorLoader](../../bolt/vector/LazyVector.h#L89) 的 `loadInternal` 只物化所访问的 child，
   由 LazyVector 缓存结果。按 `RowSet` 的逻辑下标写入长度至少为 `resultSize` 的独立向量，深拷贝变长内容。
   [RowSegment::toVector](../../bolt/row/RowSegment.cpp#L379) 会紧凑输出选中行，可复用其字段读取逻辑，
   稀疏选择不能直接拿紧凑向量作缓存。避免调用父 [RowVector::loadedVector()](../../bolt/vector/ComplexVector.cpp#L492)，它会加载并替换所有 child。
4. **切片、共享和写入**。未加载的 `slice` 仅调整逻辑行范围。因 [LazyVector 只能加载一次](../../bolt/vector/LazyVector.cpp#L268)，
   每个独立投影或切片创建自己的 child 和 loader，只共享只读批次。加载后通过缓存列读取，只有本次请求的行保证有效。
   之后若还需读取其他行，从原批次创建新的视图。已加载的 child 不再参与原槽绑定。
   写入、复用或 resize 前先将目标列替换为独立可写向量，禁止修改封存 Row。首期不启用 ValueHook 下推。

验收时对照普通 Vector 路径检查 PID 和聚合结果。分区 Project → Shuffle → Final 全程统计 key 的 loader 调用次数应为零。
另测仅访问一列、稀疏选择、重复投影、跨 part 切片、父向量先释放、长字符串、嵌套 NULL、空集合以及写入隔离。


### TODO：
1. 删除Row 的时候，有的agg function state是需要调用destroy函数的，如何在RowMetadata里实现调用 agg 的destory function
2.

### 执行层与存储层分工

**新 Row 聚合路径完全独立于 [`exec::Accumulator`](../../bolt/exec/RowContainer.h#L54)。**
仅旧 RowContainer 路径保留 [`GroupingSet::accumulators()`](../../bolt/exec/GroupingSet.cpp#L383) 和相应的建表接口。
新路径直接复用 [`GroupingSet::aggregates_`](../../bolt/exec/GroupingSet.h#L449) 中的
[`AggregateInfo`](../../bolt/exec/AggregateInfo.h#L40)，无需新增执行层描述符或转发类。

**构建计算布局。** `GroupingSet` 在建表前遍历绑定好的重载，每个聚合生成一个物理槽。下例只展示聚合部分，
其中 `needsNullBit` 是 [Row 设计](1-row.md#聚合状态与输出移交) 中拟新增的布局参数。

```cpp
row::RowOptions options;
options.accumulators.reserve(aggregates_.size());
for (const auto& info : aggregates_) {
  const auto& fn = *info.function;
  options.accumulators.push_back({
      .size = folly::to<uint32_t>(fn.accumulatorFixedWidthSize()),
      .alignment = folly::to<uint32_t>(fn.accumulatorAlignmentSize()),
      .needsNullBit = fn.needsNullBit(),
  });
}
```

- **建表与绑定**。新 Row 的分组索引直接使用 `RowSegment` 和 `RowMetadata` 定位组行，建表接口不接收旧描述符列表。
  `RowLayout::accumulators[i]` 对应 `aggregates_[i]` 的可写槽。`GroupingSet` 将槽偏移和可选 NULL 位绑定给
  `info.function`。全局聚合在单行上使用同一布局。变长状态的分配统计由执行层维护，与封存后的 `rowHeapSize` 分开。

- **封存与读回**。按逻辑聚合序号绑定源和目标。原槽传输绑定物理槽，按值导出用 `info.intermediateType` 生成普通字段。
  混合布局中两者分别索引，例如 avg 对应封存布局的第一个聚合槽，collect_list 对应第一个按值导出的字段。
  读端依据映射绑定本地重载，文件只传递类型、布局和编码信息。

- **生命周期**。`AggregateInfo::function` 持有 [`Aggregate`](../../bolt/exec/Aggregate.h)。
  `GroupingSet` 直接调用它的 `initializeNewGroups`、更新和合并方法、`extractValues` 和 `destroy`。
  `RowSegment` 只管理块和 pin。含进程内指针的可写状态在使用期间保持 pin，封存前不能直接写入 RowsFile。
  分组释放、取消或异常退出时，执行层在释放可写块前销毁已初始化且仍归自己所有的状态，每个状态只销毁一次。

| `Aggregate` 拟新增接口 | 职责 |
| --- | --- |
| `needsNullBit() const` | 默认 `true`。返回 `false` 的重载负责维护内嵌 NULL 状态或保证永不为 NULL |
| `supportsRawAccumulatorTransfer() const` | 所有定长、自包含、无行外存储的重载均须支持。声明布局标识及版本，并提供源槽合并实现；行外状态不据此传输 |
| `mergeAccumulator(group, sourceSlot)` | 合并只读源槽，sourceSlot 包含槽地址和可选独立 NULL 位 |
| `supportsRowExport()`、`prepareIntermediateRow(group, purpose, scratch)` | 默认不支持。支持的重载返回 NULL 状态、精确 heap 字节数和写入所需的只读数据。purpose 区分 Partial 与 Spill |
| `writeIntermediateRow(prepared, writer)` | 写入指定字段及预留的行内、行外区域。单值、列表、集合等复用类型对应的 Row 编码器 |
| `supportRowBasedComputing()`、`emitMergeOne(codegen, field)` | 声明读侧能力，为 JIT 生成一次合并的代码或绑定具体类型的辅助函数。复用 Vector 路径的更新逻辑、校验和溢出处理 |

后文 `addInput` 中的两个 Row 批接口可作为单函数入口。多函数时由 GroupingSet 一次绑定所有 `emitMergeOne`，
避免每个函数各扫一遍批次。可能 Spill 的 Final 还需支持再次封存。原槽路径跳过 `prepareIntermediateRow`、`writeIntermediateRow` 和 `extractAccumulators`。

对按值导出的字段，先准备一批组，按行累加这些字段的 heap 字节数，检查溢出并按完整行预留 part。每个物理 Segment 内，
一行的所有行外数据连续写入同一个 heap block。需要压缩或遍历会消耗状态的函数在准备阶段生成一次稳定快照，
计长和写入共用该快照。例如 [Spark GK](../../bolt/functions/sparksql/aggregates/PercentileApproxAggregate.h#L292)
在 Partial 导出时压缩，Spill 时跳过压缩。临时空间计入批次预算，写完释放。

写入量与预留量一致、输出批次接管数据后，才推进消费进度。已复制或按值导出的源状态可销毁。
直接移交的块由输出批次持有，源容器必须脱离该块，不能通过 `eraseRows` 写入 free list 或复用已移交槽。
失败时丢弃未发布的批次，保留源状态供清理。归并直接更新目标组，省去
[`copyKeyAndUpdateGroups`](../../bolt/exec/GroupingSet.cpp#L1377) 中逐函数构造临时 Vector 的步骤，
也无需为此实现可变 accumulator 的 `deserializeAccumulator`。

## 合并契约

所有定长、自包含、无行外存储的状态统一使用原槽传输，实现须满足以下契约。

1. **字节可搬移**。状态定长、自包含，无进程地址、外部索引或资源所有权。所有传输字节均已初始化，包括空状态、未使用字段和 padding。
   读端按约定偏移和对齐安全加载。first/last 拟改用紧凑值槽与 flags，保留三态语义，
   无效值槽也初始化，空状态和已记录 NULL 时不读取 value。紧凑槽按显式偏移访问，不依赖 optional 的内部布局。
2. **两端布局一致**。每个槽绑定聚合重载、布局 ID 和版本、槽宽、对齐、字节序、`needsNullBit()` 及槽内 NULL 编码。
   同为 16 B 的两种状态不能仅凭大小互读。版本或语义不兼容时，计划阶段协商按值导出或 Vector 路径。
   运行时发现元数据不符则拒绝读取，禁止将原槽字节当作普通 ROW 解码。
3. **合并语义等价**。源槽始终只读。直接合并与原路径导出后调用 `addIntermediateResults` 在 NULL、空组、溢出、精度及顺序要求上等价。
   尤其要验证 DECIMAL 的 Partial 溢出处理与 Spill 语义，不能因跳过导出而推迟或丢失溢出判定。
   尚未完成源槽合并与验证的定长重载暂不启用新 Row 路径，不为其增加序列化或按值导出步骤。

### ABI 与跨架构演进

当前原始 bytes 路径要求读写端的状态布局、编译器与标准库 ABI、字节序及标量表示兼容。
这些信息和布局版本随新 Row 文件元数据记录，不能仅凭槽宽判断兼容性。
同一约定内，状态直接随 Row Block 写入、压缩、传输和读回；块压缩不改变状态布局，也不属于 accumulator 序列化。
旧 RowContainer 保留现有序列化路径。

未来在采用 C++26 静态反射及相应工具链后，可生成用户定义 agg state 的字段描述和跨架构转换代码，
在架构边界处理字段偏移、padding、字节序和标量表示，兼容架构之间仍直接复制原始 bytes。
反射本身不使内存布局跨架构一致；first/last 的紧凑槽通过显式值类型和 flags 描述生成适配器，不依赖 optional 的内部布局。
跨架构适配作为后续扩展，当前设计不引入逐 accumulator 手写序列化。

外部消费者仍按逻辑类型读取 intermediate value。例如全 NULL 的 avg(BIGINT) 在
[Presto](../../bolt/functions/lib/aggregates/AverageAggregateBase.h#L173) 输出 NULL，在
[Spark](../../bolt/functions/sparksql/aggregates/AverageAggregate.cpp#L58) 输出 `(0, 0)`，两者最终结果均为 NULL。
只有跨到该边界时才将内部计数字段解码为对应表示，不能把带标记的计数当成有符号 BIGINT 输出。


### addInput

Partial 使用现有 addRawInput / addSingleGroupRawInput。Final 按批 pin 输入，通过哈希表查找或创建目标组。
[Spill 归并](#多路归并与按行聚合) 按有序输入的相邻 key 确定当前组，无需查哈希表。两者共用同一段按行合并逻辑。
全局聚合复用单组入口。拟在 [Aggregate](../../bolt/exec/Aggregate.h) 增加以下接口，示意签名如下。

```cpp
virtual bool supportRowBasedComputing() const { return false; }

virtual void addIntermediateResultsRow(
    char** groups,
    const RowBatchView& input,
    const RowField& field);

virtual void addSingleGroupIntermediateResultsRow(
    char* group,
    const RowBatchView& input,
    const RowField& field);
```

默认合并方法报未实现错误，仅具体支持的重载开启能力。Row raw input 留待后续扩展 addRawInputRow 和 addSingleGroupRawInputRow。
批接口负责绑定输入和目标组，JIT 将各函数的单行 merge 内联到同一行循环，避免逐字段虚调用。

RowBatchView 由读批次持有的 pin 保护，提供按 part 解析的行地址及 heap base。
RowView / RowStructView 提供 isNullAt、valueAt、structAt、arrayAt、mapAt。
RowArrayView 提供 size、isNullAt 和按下标读取，RowMapView 提供 keys 和 values 两个等长视图。
这些只读视图不构造 BaseVector，也不拥有数据。按值导出的字段使用上述类型视图。
原槽路径按绑定偏移直接读字节。以下示意 avg 在内部 Row 上合并，`loadCountWord` 和 `storeCountWord` 按无符号位模式访问偏移 8。

```cpp
constexpr uint64_t kNull = uint64_t{1} << 63;
constexpr uint64_t kMaxCount = kNull - 1;
auto srcCount = loadCountWord(src);
if ((srcCount & kNull) == 0) {
  auto dstCount = loadCountWord(dst) & kMaxCount;
  BOLT_USER_CHECK_LE(srcCount, kMaxCount - dstCount);
  storeSum(dst, loadSum(dst) + loadSum(src));
  storeCountWord(dst, dstCount + srcCount);
}
```

读入时校验空状态的低 63 位为零，非空状态计数大于零。目标空组的 sum 已初始化为零，
写入相加后的计数自然清除标记。原始输入更新、按行合并和最终提取共用这些访问方法。
跨批保留字符串或嵌套值时，目标组必须复制获选数据或明确接管底层块的生命周期。

### getOutput、Shuffle 与 Spill

1. **封存**。冻结原槽，仅为按值导出的字段准备和写入中间值。若复用不可变 key 块，变长 payload 放入独立 RowSegment，两个 Segment 按逻辑行号对应。共用 Segment 时按完整行规划同一个 heap 切片。
2. **Shuffle 分区**。分区表达式直接读取 key。重排行时同步移动 key 和 payload，原槽按字节搬移，只修复需要重定位的引用。连续切片满足布局和所有权要求时直接移交。
3. **传输**。[RowsFile 的现有 footer](../../bolt/row/RowsFile.cpp#L145) 对 accumulator 仅记录 size 和 alignment。拟扩展格式并升级版本，按逻辑聚合序号记录原槽或按值导出的选择、对应物理字段及合并契约中的布局信息。Shuffle 与 Spill 共用描述，按批记录，无需给每行加类型头。旧读端使用预先协商的兼容路径。
4. **读回**。发布 View 前校验布局、槽范围、对齐、NULL 编码、逻辑行数以及每个 part 的范围。校验 `rowHeapSize`、引用所属行、集合长度、子区段边界及偏移单调性。所有长度运算检查溢出。
5. **[Spill](#spill)**。输入期写有序 run，输入结束后按 key 多路归并。输出期首次 Spill 只顺序写出和读回未消费的组。
6. **内存仲裁**。输出 cursor 记录已消费的逻辑行。写入完成且读者释放 View 后解除对应 pin。只有 writer、下游及后续 part 均不再引用时才能释放逻辑块。仲裁时优先释放已消费块，再按批 spill，保留当前批所需的 pin 和写出空间。


## 实现顺序与验收

启用条件:
 - JIT 已开启、
 - 无 sortingKeys、mayPushdown 为 false，排除 DISTINCT

| 阶段 | 范围 | 重点验证 |
| --- | --- | --- |
| 1 | 原槽传输，先做整数和浮点 sum、avg，再扩展 count、variance | 与 Vector 路径对照 NULL、空组、全局聚合、多批次和溢出语义，纯定长状态不申请 heap |
| 2 | ROW 内含 VARCHAR，扩展 first/last、min_by/max_by | 比较失败时跳过值内容，获选值在输入 unpin 后仍有效 |
| 3 | ARRAY、MAP 的标量和字符串子列 | 验证空集合、NULL 元素、重复键、长值和跨 part 合并 |
| 4 | 递归嵌套集合与复杂 sketch | 验证多级 NULL、超大行、损坏 offsets、跨进程读回及强制换址 |

首期检查 `bolt_row` 的头文件和链接依赖不引入执行层。新 Row 的建表、全局聚合、封存、归并和清理均不构造旧描述符，
也不调用 `GroupingSet::accumulators()`。验证混合布局的逻辑序号映射以及取消、异常路径的状态销毁次数。
逐字节对比同一源槽封存前、分区重排后、Shuffle 和 Spill 读回后的内容，验证独立 NULL 位随行移动。
检查原槽路径的 `extractAccumulators`、按值导出和 accumulator 序列化调用次数均为零。
覆盖所有定长、无行外存储的函数族，包括紧凑 first/last、定长统计结构和 4096 B bitmap；
验证完整原始 bytes、flags、NULL 表示及已初始化 padding 随 Row 保留，ABI 不兼容时拒绝直接读入。
first/last 覆盖三态初始化、`[NULL, 7]`、`[7, NULL]`、ignore-null、多批次和空源槽合并，
验证 BIGINT 槽宽 9 B、非对齐访问、flags 保留位校验和外部 Spark valueSet 适配。
复杂值另外验证从非 NULL 替换为 NULL 时释放旧内容，以及封存后原状态销毁和输入 unpin 的生命周期。
min/max-by-N 验证计算态与封存态槽宽均为 16 B、union 阶段标记、空候选与 NULL value、n 和候选数量校验，
覆盖字符串及复杂值封存、输入 unpin 后的目标状态有效性、失败与取消路径的 RuntimeState 单次销毁。
检查文件中只写 HeapRef 和候选集合，Queue 指针不落盘，并单独统计行内缩减与行外 RuntimeState 的内存开销。
array_agg、collect_list、collect_set 验证计算态和封存态固定槽均为 8 B、union 阶段标记和容器单次释放。
覆盖空数组与 NULL、重复元素、NULL 元素、字符串和嵌套值、多批 list 追加与 set 去重，
验证文件不包含进程指针，输入 unpin 后目标集合仍有效，并统计行外容器及元素的真实内存。
覆盖全组无需独立 NULL 位、sum 与 avg 混排、avg 与 collect_list 混排、首次有效更新、全 NULL、计数上限及溢出，
并验证同宽异构槽、错误版本及非法 NULL 编码会被拒绝。
DECIMAL 原槽另外覆盖正负净溢出、溢出抵消、低 63 位计数上限、未对齐切片读取和空状态初始化。
验证 32 B 源槽与文件读回字节一致、没有 Heap Block 分配或独立 NULL 位，且旧 RowContainer 的序列化仍按原契约工作。

Spill 验收以同一输入不触发 Spill 的结果为基线，分别强制以下场景。

- 输入期触发一次或多次回收，覆盖空尾表、非空尾表、单个 run、混合 Hash Agg 与 bypass 的多个 run。
  相同 key 跨 part、批次和 run，每个输出批只容纳一组，验证首尾组无丢失或重复，覆盖 NULL、NaN、正负零和多列键。
- 限制归并路数强制多轮归并，验证 first/last 和 collect_list 的本地顺序，检查原槽字节、长字符串换址和集合边界。
  统计同时打开的文件数、峰值 pin 字节数及当前组的行外内存，确认读端不加载整个 run。
- 输出部分结果后首次回收，核对落盘行数等于未消费组数，排序和多路归并次数均为零。
  在写入、提交和归并时注入失败或取消，检查文件清理、pin 释放和源状态单次销毁。

每阶段覆盖 Spark 和 Presto 的实际重载、Partial → Shuffle → Final、Spill 多路归并及内存仲裁。
对照同一输入的 Vector 基线，浮点结果采用原聚合测试的误差规则。
性能测试分别记录导出、传输、读回、merge 耗时、传输字节数和峰值内存。
对比 Row、块压缩 Row 和 DenseRow 路径，区分解码与计算成本，覆盖小整数、高 NULL 比例、宽 ROW、长数组和分组倾斜。
