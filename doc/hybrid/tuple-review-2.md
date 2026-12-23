# bolt::Tuple 第二轮设计评审

评审对象为 [Tuple 设计](1-tuple.md)，关联 [Row-based Aggregation](2-row-based-agg.md)、[CompositeRowVector 路径](CompositeRowVector.md) 和 [第一轮评审](1-tuple-review.md)。Bolt 源码与原始设计行号以 `hybrid@695be456` 为准，DuckDB 源码以 `dd6785a4687c` 为准。以下区分现有实现、设计缺口和建议方案。

## 结论与优先级

建议保留分组 null bitmap、逻辑 chunk 与物理 block 分离、不可变字符串单调分配的方向。第一阶段先按设计中的 12 列输入做存储和文件往返，暂不改算子。最大的设计决策是 **Writer 在什么时候知道一行需要多少行外空间**。这个选择决定 part 的结构、重定位方式和可独立回收的范围。

**DuckDB 在写入前按整行预留空间，保证一个 part 至多依赖一个 tuple heap block。Bolt 的 BmRowContainer 按值分配，允许一行引用多个 heap block，按 chunk 记录所有相关块。** 两套方案均可行。当前草案采用了前者的 part 描述符，分配规则仍允许后者的写入行为。

| 优先级 | 评审项 | 需要确定的行为 |
| --- | --- | --- |
| P0 | 1. 单行多 heap | 明确预留单位和超大行策略 |
| P0 | 2. 地址重定位 | 多轮 spill 和重载后，指针与记录的基址始终一致 |
| P0 | 3. Block 所有权 | 逻辑块可重新 pin，未访问时允许回收 |
| P0 | 4. 文件格式 | 独立进程可恢复布局、批次和引用 |
| P0 | 5. Shuffle 分区 | 单个分区流无需访问全局文件尾即可读取 |
| P1 | 6–9. 生命周期和行布局 | 跨批次引用、步长、控制位与对齐有明确约束 |
| P1 | 10–13. 算子接入 | 分离布局、聚合语义、分区哈希、内存仲裁保持正确 |
| P2 | 14–16. 复用和验收 | 复用已有 BM 机制，独立验证正确性和性能收益 |

P0 中的分区协议影响未来 Shuffle 接入。独立可寻址的本地文件仍可先用 footer 验证存储层。

## 1. 一行引用多个 heap block 时如何处理

[分配器草案](1-tuple.md#L156-L164) 提到小字符串从 arena 分配，大字符串单独分配。[TupleChunkPart](1-tuple.md#L205-L226) 只有一组 `heapBlockIdx / heapBlockOffset / oldBasePtr / newBasePtr`。如果一行的 A、B 两列分别指向不同的块，把 `count` 减到 1 也无法让一个基址同时解释这两个指针。

### 1.1 用同一行对照两种写法

假设一个 heap block 容量为 256 B，H0 已使用 216 B，剩余 40 B。下一行有两个非内联字符串 A、B，分别为 30 B 和 50 B。假设固定行在 R0 还有空间，下面使用半开区间。

| 路径 | H0 | H1 | 该行依赖 |
| --- | --- | --- | --- |
| DuckDB 普通 tuple 写入 | 剩余 40 B 放不下整行 | A 在 [0,30)，B 在 [30,80) | R0、H1 |
| BmRowContainer 逐字段写入 | A 在 [216,246)，余 10 B | B 在 [0,50) | R0、H0、H1 |

```text
DuckDB
  R0    ... [previous rows] | [row i: A, B] ...
  part       P0 -> H0       |  P1 -> H1
  H0    [216 B used][40 B unused]
  H1    [A 30 B][B 50 B] ...

BmRowContainer
  R0    ... [row i: A -> H0+216, B -> H1+0] ...
  H0    [216 B used][A 30 B][10 B unused]
  H1    [B 50 B] ...
  chunk owns R0, H0 and H1
```

即使 A、B 各自都小于默认块大小，两者之和也可能超过一块。再考虑 `32 B + 300 KiB + 64 B + 400 KiB`，逐个大字符串独立分配时，同一行可能引用三个块。按整行预留时，所需空间是 700 KiB + 96 B，可以分配一个超大块。

### 1.2 DuckDB 如何保证单个 part 只引用一个 heap block

DuckDB 的 [TupleDataChunkPart](https://github.com/duckdb/duckdb/blob/dd6785a4687cd22ed75fc190d854efd43bee5909/src/include/duckdb/common/types/row/tuple_data_segment.hpp#L36-L58) 记录 row block 和 heap block 各自的索引与偏移、`base_heap_ptr`、`total_heap_size`、行数和重定位锁。一个 chunk 可以包含多个 part，一个 part 对应连续行及至多一个 heap 切片。

1. **累计每行大小。** [AppendUnified](https://github.com/duckdb/duckdb/blob/dd6785a4687cd22ed75fc190d854efd43bee5909/src/common/types/row/tuple_data_collection.cpp#L391-L411) 依次调用 `ComputeHeapSizes → Build → Scatter`。[ComputeHeapSizes](https://github.com/duckdb/duckdb/blob/dd6785a4687cd22ed75fc190d854efd43bee5909/src/common/types/row/tuple_data_scatter_gather.cpp#L110-L174) 将 `heap_sizes[i]` 清零，按列累加到每一行。普通 VARCHAR 只需为非内联内容预留空间，嵌套类型有各自的大小计算。这里仍然可以按列批量处理。
2. **确定能放下的完整行数。** [BuildChunkPart](https://github.com/duckdb/duckdb/blob/dd6785a4687cd22ed75fc190d854efd43bee5909/src/common/types/row/tuple_data_allocator.cpp#L278-L362) 先按固定行宽和 row block 剩余空间限制行数，再检查 heap。当前 heap 能容纳第一行时复用它，否则按 `max(blockSize, firstRowHeapSize)` 申请块。若候选行的 heap 总量超限，只取放得下的最长整行前缀。总量为零时记录空 heap。
3. **跨块就继续生成 part。** [Build](https://github.com/duckdb/duckdb/blob/dd6785a4687cd22ed75fc190d854efd43bee5909/src/common/types/row/tuple_data_allocator.cpp#L211-L273) 按实际放下的行数推进。row block 尚有空间而 heap 已满时，下一 part 可以继续使用相同的 row block。整个追加范围能放入原 part 且 heap 基址未变时，[快速路径](https://github.com/duckdb/duckdb/blob/dd6785a4687cd22ed75fc190d854efd43bee5909/src/common/types/row/tuple_data_allocator.cpp#L136-L194) 可直接扩展原 part。
4. **为每行设置写入游标。** [InitializeChunkStateInternal](https://github.com/duckdb/duckdb/blob/dd6785a4687cd22ed75fc190d854efd43bee5909/src/common/types/row/tuple_data_allocator.cpp#L509-L520) 用前缀和求出 `heap_locations[i]`。[Scatter](https://github.com/duckdb/duckdb/blob/dd6785a4687cd22ed75fc190d854efd43bee5909/src/common/types/row/tuple_data_scatter_gather.cpp#L38-L54) 把非内联字符串复制到该行游标处，写入指针，再推进该行游标。因此按列写入也能使同一行的变长内容连续。
5. **按 part 恢复指针。** [重新 pin](https://github.com/duckdb/duckdb/blob/dd6785a4687cd22ed75fc190d854efd43bee5909/src/common/types/row/tuple_data_allocator.cpp#L488-L507) 后，在锁内比较基址。地址变化时按 [字段类型修复引用](https://github.com/duckdb/duckdb/blob/dd6785a4687cd22ed75fc190d854efd43bee5909/src/common/types/row/tuple_data_allocator.cpp#L614-L657)，再更新保存的基址。该 part 内的普通字符串使用同一组新旧基址，无需逐字段判断归属哪个块。

例如 `heap_sizes = [30, 80, 0, 25]`，当前块还剩 40 B，固定行空间充足。第一 part 接收第 0 行，第二 part 在新块接收第 1–3 行，合计 105 B。第二 part 的行起点相对切片分别为 0、80、80，零长度行不消耗空间。

**适用边界。** 以上约束覆盖 TupleDataCollection 负责写入的变长列。聚合函数内部还有独立的 [aggregate allocator](https://github.com/duckdb/duckdb/blob/dd6785a4687cd22ed75fc190d854efd43bee5909/src/execution/aggregate_hashtable.cpp#L53-L64)。在这个 DuckDB 版本中，可导出的聚合状态另有 [spill 计划和状态序列化](https://github.com/duckdb/duckdb/blob/dd6785a4687cd22ed75fc190d854efd43bee5909/src/execution/aggregate_state_spilling.cpp#L41-L131)。不能由普通 tuple 的单 heap 约束推断任意 accumulator 内部引用都能按同一基址修复。

### 1.3 BmRowContainer 如何允许一行引用多个 heap block

[BmSegmentCollection 的设计说明](../../bolt/exec/bm/BmSegmentCollection.h#L37-L58) 明确了取舍。逐行接口允许调用方先拿到固定行槽位，随后才知道各个字段长度。一个物理 chunk 绑定一个 row block，独占该 chunk 所需的零个或多个 heap block，heap block 不跨 chunk 共享。

1. **逐行写入。** [storeStringValue](../../bolt/exec/bm/BmRowContainerStore.cpp#L207-L235) 直接保存内联值。外部字符串只检查当前这个值是否放得下。空间不足则调用 [ensureHeapBlockInChunk](../../bolt/exec/bm/BmSegmentCollection.h#L91-L101)，新块大小取 [默认块大小与本次请求的较大值](../../bolt/exec/bm/BmSegmentCollectionWrite.cpp#L80-L87)。因此单个值连续，一行的多个值可以落在不同块。
2. **批量写入。** [appendBatch](../../bolt/exec/bm/BmRowContainerBatch.cpp#L147-L170) 先预留固定行范围，再按列写入。正常复制路径在 [每个字符串上调用 reserve](../../bolt/exec/bm/BmRowContainerBatch.cpp#L385-L403)。同一行的两列即使都很短，也可能因为中间写入了其他行而分属不同块。仅用于 benchmark 的引用输入模式应单独看待。
3. **记录块归属。** [ChunkData 和 HeapBaseRef](../../bolt/exec/bm/BmSegmentTypes.h#L29-L81) 保存 `heapBlocks[]` 和 `heapBases[]`。每个基址记录含 block ID、旧地址和容量。[recordHeapBase](../../bolt/exec/bm/BmSegmentCollectionWrite.cpp#L43-L64) 按追加顺序登记块，一个 chunk 内无需为每个字段另存 block ID。
4. **重新加载。** [BmRowBlockLoader](../../bolt/exec/bm/BmRowBlockLoader.cpp#L56-L138) pin 所需的 row block 和该 chunk 的全部 heap block，按 block ID 建立当前基址映射。[BmStringViewRebaser](../../bolt/exec/bm/BmStringViewRebaser.h#L37-L143) 收集地址变化的区间，跳过 NULL 和内联值。单区间走快速路径，多区间逐个匹配，修复后更新基址，Loader 将改写的 row block 标脏。

对前面的 A、B，若 H0 从 `0x1000` 移至 `0x5000`，H1 从 `0x3000` 移至 `0x9000`，则 A 从 `0x10D8` 修复为 `0x50D8`，B 从 `0x3000` 修复为 `0x9000`。若只移动 H1，A 无需修改。现有 [多字符串列回读测试](../../bolt/exec/bm/tests/BmRowContainerReadTest.cpp#L1347-L1394) 使用两列 VARCHAR、32 行和 256 B heap，可作为测试起点。

### 1.4 对 Tuple 的建议

| 维度 | DuckDB 普通 tuple 路径 | BmRowContainer 正常复制路径 |
| --- | --- | --- |
| 预留粒度 | 按行累计，再按连续行分配 | 按单个值分配 |
| 单行引用 | 至多一个 tuple heap block | 允许多个 heap block |
| 元数据 | 每个 part 一段 row、一段可选 heap | 每个 chunk 一个 row block、多组 heap 基址 |
| 重定位 | 已知所属块，按 part 修复 | 扫描变长列，匹配发生移动的旧地址区间 |
| 成本 | 多一遍大小计算，块尾可能留空 | 省去整行预计算，pin 和重定位粒度较粗 |
| 适用场景 | 批量追加、不可变输出、按行搬运 | 逐字段写入、事前无法确定整行长度 |

建议第一阶段的 `RowVector → Tuple` 采用 DuckDB 式预留，维持现有单 heap 描述符，补上 `heapSize` 和无 heap 标记。每一行恰好属于一个 part，任何非内联字段都必须完整落在该 part 的 heap 切片内。超大分配按整行总量触发。超出可表示大小时显式拒绝或回退，并在分配前做溢出检查。

[聚合输出草案](2-row-based-agg.md#L56-L60) 希望复用 key heap，另建 accumulator heap。若必须保留这项能力，可以把一段行的 key 与 accumulator 引用分别描述，或采用多 heap 映射。给同一行范围简单追加第二个扫描 part 会使行数和字段归属含混。第一版可先支持固定大小的 SUM、AVG 状态，变长状态输出时再选择重新打包或扩展映射。

## 2. 地址重定位与重复 spill

[草案的 oldBasePtr 和 newBasePtr](1-tuple.md#L205-L215) 可以描述一次迁移。重复迁移还需要保证元数据与下一次读到的 row block 内容一致。以一个始终位于 heap 偏移 `0x100` 的字符串为例。

| 时刻 | row 内的地址 | 记录的 heap 基址 | 结果 |
| --- | --- | --- | --- |
| 首次写出 | 0x1100 | 0x1000 | 磁盘保存旧指针 |
| 新位置读回并修复 | 0x5100 | 0x5000 | 内存中的行已经改变 |
| 未标脏就淘汰，再读旧副本 | 0x1100 | 0x5000 | 从旧指针减去新基址已经得不到 0x100 |

[BufferManager](../../bolt/common/memory/bm/BufferManager.h#L93-L106) 允许 [丢弃有磁盘副本且干净的驻留块](../../bolt/common/memory/bm/BlockStateMachine.cpp#L98-L115)。原地修复必须在持有 pin 时遵守 `MarkDirty` 协议，确保修复期间没有读者观察到半更新状态。关联测试 [再次淘汰和重载](../../bolt/exec/bm/tests/BmRowContainerReadTest.cpp#L613-L635) 还验证了修复会触发重新写出。

| 表示 | 优点 | 代价 |
| --- | --- | --- |
| 原生 StringView | 可直接复用已有比较、聚合代码 | 重载后可能扫描并改写行，只读查询也可能产生写回 |
| 相对 heap offset | 只读块迁移无需改写，文件不含进程地址 | 访问时需解析基址，现有原生 StringView 接口需要适配 |

建议在不可变输出和文件中优先验证相对 offset。明确它相对于块首还是 part 切片首，约定短串内联、长串长度和前缀的编码。若计算阶段使用原生指针，需测量封存时转换的成本。`next`、payload 指针、复杂类型和 accumulator 内部引用都需逐类处理。仅修复字符串不能使所有状态可迁移。

## 3. 分开管理逻辑块与 pin

[TupleSegment 草案](1-tuple.md#L228-L235) 只保存 `vector<BufferHandle>`。根据 [BM 所有权约定](../../bolt/common/memory/bm/Usage.md#L8-L19)，`shared_ptr<BlockHandle>` 保留逻辑块，`BufferHandle` 表示一次 pin，后者只能移动并在[析构时自动 Unpin](../../bolt/common/memory/bm/BufferHandle.cpp#L70-L85)。长期保留所有 pin 会阻止回收。若销毁 pin 又没有保留逻辑引用，将失去重新加载的入口。

建议 Segment 保存稳定 block ID、逻辑引用、capacity 和 used。写入上下文持有活跃块的 pin，扫描批次只持有所需块的 pin。输出可以共享一个拥有这些 pin 的对象。Metadata 应由 Segment 持有或共享，避免构造方退出后留下悬空引用。BufferManager 必须活得比全部块和 pin 更久，成员析构顺序也要满足这一点。

[BM 当前为单线程所有权模型](../../bolt/common/memory/bm/Usage.md#L335-L351)。若下游在其他线程释放最后一个批次，需将释放操作交回所属线程或提供外部同步。`shared_ptr` 只能解决对象生存期，无法串行化管理器操作。

## 4. 文件必须能独立恢复

[TuplesFileFooter 草案](1-tuple.md#L239-L269) 适合作为内存示意。落盘时要逐字段编码，不能直接复制 `std::vector`、`TypePtr`、裸指针和平台相关的 `size_t`。建议文件协议包含以下信息。

| 层次 | 最小信息 |
| --- | --- |
| 文件或独立帧 | magic、版本、字节序、布局标识、总行数、各数组计数 |
| Schema | 完整 schema，或由执行计划提供并校验指纹。聚合状态另带编码版本 |
| Layout | 行步长、字段类型和偏移、null 位、变长引用编码及必要的前缀信息 |
| Block 数组 | ID、种类、文件偏移、有效原始长度、实际写出长度、压缩和校验信息 |
| Part 数组 | row block ID、行偏移、行数、可选 heap block ID、heap 偏移和有效长度 |
| Chunk 数组 | firstPart、partCount、rowCount，或明确读端允许重新分批的规则 |
| 可选文件尾 | 固定 8 字节 footerOffset，约定相对于文件首还是分区首 |

文件偏移、长度和总行数建议采用 64 位。32 位绝对文件偏移无法覆盖 4 GiB 及以上的位置。块内偏移和局部计数可保留 32 位，前提是限制并验证单块大小。禁止把 `oldBasePtr`、`newBasePtr` 或进程内链表写成读端需要解引用的地址。

写出时只传有效范围，处理未初始化的 padding、NULL 槽位和已删除行。已有 BM 会 [清理未使用的 heap 尾部](../../bolt/exec/bm/BmSegmentCollection.cpp#L35-L46)。读端在分配和解引用之前验证版本、计数、引用 ID、范围、解压长度与校验值。以下约束使用带溢出检查的运算。

```text
footerOffset <= fileSize - trailerSize
blockOffset + storedSize <= dataEnd
rowOffset + rowCount * rowStride <= rowBlock.used
heapOffset + heapSize <= heapBlock.used
relativeStringOffset + stringLength <= part.heapSize
sum(part.rowCount for part in chunk) == chunk.rowCount
```

最后一条字符串检查采用相对于切片首的 offset。空 heap 只允许没有外部引用的行。还要检查 trailer 足够长、字段落在 stride 内、part 范围不重叠且无遗漏。

## 5. Shuffle 分区必须能独立消费

[文件尾读取方案](1-tuple.md#L261-L274) 依赖可寻址的完整文件。Spark 的 [ReaderStreamIterator](../../bolt/shuffle/sparksql/ReaderStreamIterator.h#L36-L43) 仅提供 `InputStream`。[AggBasic 的分区用例](../../bolt/exec/tests/AggBasic.cpp#L306-L342) 将每个 map 文件按 partition 长度切开，同一个 reducer 只拿到属于自己的多个区间。它可能看不到全局 footer，也没有随机跳到流末尾的保证。

```text
Map 0   [P0 frame 0][P0 frame 1] [P1 frame 0]
Map 1   [P0 frame 0]              [P1 frame 0][P1 frame 1]
                         ↓
Reducer 0   Map 0 的 P0 流 + Map 1 的 P0 流

每帧    [长度和版本][布局标识、块表、part 表][行数据][heap 数据][校验]
```

建议使用有长度前缀、可顺序解码的独立帧。本地文件可另带索引。每个帧的依赖都能从该分区流和已知执行计划恢复。明确空分区、跨帧批次、压缩和输入截断的处理。

若一个 row block 的行依次属于 `P0、P1、P0、P2、P1`，其 heap 也可能混放。整块直接发送会带上其他分区的数据。可选择以下路径。

| 分区策略 | 主要成本 |
| --- | --- |
| 初写时按 partition 分块 | 可直接发送，活跃分区多时会保留很多未写满的块 |
| 输出时按 partition 重排 row 和 heap | 多一次复制，帧独立且方便顺序 I/O |
| 共享块加 selection | 本地能少复制，跨网络时可能重复发送且延长块生命周期 |

建议先做输出时重排，对已经连续且自包含的范围再加直接搬运路径。分别测量行列转换、逐字段编码、分区复制和网络字节数。

## 6. Cursor 与批次释放

[Partial 输出的 cursor](1-tuple.md#L162) 表示当前消费者的进度。若 C0 和 C1 共用 H0，消费完 C0 后 C1 仍需要 H0。还可能出现 C0 引用 H0、C1 全部内联、C2 再次引用 H0。[DuckDB 的扫描逻辑](https://github.com/duckdb/duckdb/blob/dd6785a4687cd22ed75fc190d854efd43bee5909/src/common/types/row/tuple_data_allocator.cpp#L369-L375) 专门保护了这个场景。

[HashAggregation](../../bolt/exec/HashAggregation.cpp#L439-L457) 会在 partial flush 后调用 [GroupingSet::resetTable](../../bolt/exec/GroupingSet.cpp#L936-L940)。如果下游仍保存上一批，旧地址和元数据需要独立的所有权。建议区分三个动作。

- **Consume** 记录某个消费者已处理的范围。其他读者和 writer 仍可持有依赖。
- **Unpin** 最后一个地址使用者离开后允许回收驻留内存，保留后续重新 pin 的能力。
- **Release** 所有逻辑读者和写入者都不再需要该块时删除引用。保留稳定 ID，避免删除 vector 首元素使后续索引整体偏移。

参考 [ScopedLoadedRows 的共享机制](../../bolt/exec/bm/BmRowContainerRead.h#L62-L68) 和 [FIFO 释放限制](../../bolt/exec/bm/BmSegmentCollectionRelease.cpp#L38-L77)。多分区交错、行重排或异步读取时，需要按块依赖计数或最后使用位置判断释放条件。

## 7. 物理布局与寻址

[布局图](1-tuple.md#L22-L28) 和 [TupleLayout 草案](1-tuple.md#L185-L203) 还需补全以下约定。

- 明确 `fixedRowSize`、`rowStride`、每行行外字节数和 prefix 大小。[RowContainer::rowSize](../../bolt/exec/RowContainer.h#L346-L350) 包含变长大小，不能用来定位下一行。建议一个 Segment 固定一种布局。若支持中途 [关闭 normalized key](../../bolt/exec/RowContainer.h#L809-L817)，应在步长变化处切换布局并明确行指针原点。
- part 内按字节计算 `rowBlockBase + rowOffset + localIndex * rowStride`。跨 part 扫描应先定位 part，再用局部行号。随机访问可用累计行数索引，重排后用 selection 或 RowId。普通紧凑字段使用安全的未对齐访问，accumulator 则要求首地址、偏移和步长均满足其对齐要求。
- 每列记录 offset、width、nullByte、nullMask、变长标记。non-nullable 列需要安全的字节索引和零 mask，见 [RowColumn](../../bolt/exec/RowContainer.h#L177-L210)。物理 null byte 去重，保存 fieldMask 和初始值，避免初始化覆盖其他字段或控制位。复用参照 [initializeRow](../../bolt/exec/RowContainer.cpp#L568-L595)。
- [现有 RowFormatInfo](../../bolt/exec/RowContainer.h#L2140-L2154) 以 `rowSizeOffset` 截取固定前缀，[ContainerRow2RowSerde](../../bolt/exec/ContainerRow2RowSerde.cpp#L20-L28) 按此前缀复制。若 row size 放在 payload 前且照用该路径，后面的字段会被截断。可把 row size 放到所有字段和 bitmap 之后，或显式使用独立编码。

## 8. Null byte 的局部最优性

[距离定义与布局算法](1-tuple.md#L38-L139) 采用字段起始位置到 null byte 的等权绝对距离之和。建议保留独立分组、优先复用 padding、插入后重新对齐和确定性 tie-break。以下为组首在 0、无额外控制信息时按候选边界枚举的结果。

| 紧凑字段或 accumulator | 对齐 | null byte | 组大小 | D(b) |
| --- | ---: | ---: | ---: | ---: |
| 1 个 BIGINT | 1 | 0 | 9 | 1 |
| 8 个 BIGINT | 1 | 32 | 65 | 132 |
| 8 个 8 B accumulator | 8 | 31 | 72 | 154 |
| 4 个 BIGINT 和 4 个 StringView | 1 | 32 | 97 | 180 |

**插入 next 后最优位置会变化。** 三个紧凑 BIGINT key，控制位共享 bitmap，next 为 8 B 且紧跟 bitmap。仅放 null byte 时会选 8。按最终字段起点重新计算得到下表。

| 物理顺序 | key 起点 | null byte | D(b) |
| --- | --- | ---: | ---: |
| K0、N、Next、K1、K2 | 0、17、25 | 8 | 8 + 9 + 17 = 34 |
| K0、K1、N、Next、K2 | 0、8、25 | 16 | 16 + 8 + 9 = 33 |

[当前实现](../../bolt/exec/RowContainer.cpp#L467-L508) 先分组再插入控制信息。若要求最终布局也满足局部最优，最后一组应把控制字节和 next 一并纳入候选，或把 next 放在完整 key 区域之后。

字节距离与 cache miss 还受行起点和访问模式影响。65 B 步长会改变相邻行的 cache line 相位。对齐示例中 64 B 扩为 72 B，千万行单组相差约 76 MiB。这个数字是与不含 bitmap 的基准组比较，不能解释为相对旧布局的实测增量。建议对比优先最小距离、最小步长、减少跨 cache line 访问三种目标。

## 9. Free 和 probed 控制位

单个紧凑的 nullable BIGINT 把 null byte 放在 0。若 free bit 复用该位置，[eraseRows](../../bolt/exec/RowContainer.cpp#L629-L639) 设置标记后，写入[行首空闲链表指针](../../bolt/exec/RowContainer.h#L1059) 会覆盖标记。沿用此机制时保证行槽至少容纳指针，free byte 偏移至少为 `sizeof(void*)`。没有 key、无 nullable key、剩余位不足时单独分配控制字节。第一阶段若只按块释放，可省略 free list。

并行 Join 需要另行检查共享字节。[HashProbe](../../bolt/exec/HashProbe.cpp#L1287-L1290) 会写 probed 标记，[setBit](../../bolt/exec/RowContainer.cpp#L154-L163) 使用普通读改写。若同一行存在并发读写，普通 key null 读取与 probed 更新共享一个 byte 就有数据竞争风险。可使用独立原子 bitmap 或每个 worker 记录、结束时合并。此风险尚未通过 TSAN 复现。

## 10. Keys 和 payload 分离

[分离布局](1-tuple.md#L142-L153) 用不同 Segment 存储两侧，还要定义行与行如何对应。payload block 移动后，key 里的原生 payload 指针会失效。建议使用稳定的 `(segmentId, blockId, rowOffset)`，或在两边同序分配、行号始终同步时使用共同的逻辑行号。删除、排序和压缩要明确是否同步更新两侧。

[GroupingSet](../../bolt/exec/GroupingSet.cpp#L359-L378) 只为每个 aggregate 设置一套 offset。[Aggregate](../../bolt/exec/Aggregate.h#L354-L403) 从同一 group 地址访问状态、null 位和行大小。若 `lookup.hits[i]` 指向 key row，应在更新前批量生成 payload row 指针，并将对应 null 位和大小统计放在该基址能访问的范围内。

宽 payload 的 Sort、低命中率 Join 值得优先验证分离布局。高命中率 Join 和宽聚合需要测量额外寻址的成本。少量 accumulator 的 Agg 建议先合并存放。Shuffle 则优先确保每个传输单元拥有完整引用。

## 11. 物理 accumulator 与 SQL 中间结果

[每个 accumulator 作为一个布局字段](1-tuple.md#L40-L44) 便于分配空间。向下游输出时要明确是直接合并内部状态，还是暴露 SQL 中间类型。以 `AVG(BIGINT)` 为例，内部状态为 `SumCount<double>`，Partial 输出为 `ROW(DOUBLE, BIGINT)`，Final 输出为 DOUBLE。

对同一 key 的两行 NULL 输入，[Spark AVG](../../bolt/functions/sparksql/aggregates/AverageAggregate.cpp#L45-L65) 输出非空的 `(0, 0)`，而 [Presto 使用的基础实现](../../bolt/functions/lib/aggregates/AverageAggregateBase.h#L153-L184) 将中间 ROW 标为 NULL。直接把 accumulator 的 null bit 暴露给表达式会丢失差异。

建议 Metadata 分别记录逻辑 schema、状态宽度与对齐、状态版本，以及直接 merge、重定位、导出和销毁能力。支持 `supportAccumulatorSerde()` 表示可以通过专用接口序列化，无法据此推断原始状态可以直接复制。接入 [Tuple Agg](2-row-based-agg.md#L23-L48) 时，先只对明确支持的状态和执行模式开启直接合并，并保留物化回退。

## 12. 分区哈希与算子边界

[HashFunctionEvaluator 支持计划](1-tuple.md#L271-L274) 还需要说明 Tuple 如何到达 Project。当前 [Operator](../../bolt/exec/Operator.h#L233-L249) 通过 RowVectorPtr 交接，[分区投影示例](../../bolt/exec/tests/AggBasic.cpp#L250-L269) 生成 `spark_hash(id) AS pid`，[Spark Hash](../../bolt/functions/sparksql/Hash.cpp#L1164-L1217) 有直接使用 DecodedVector 的路径。[Shuffle Writer](../../bolt/shuffle/sparksql/BoltShuffleWriter.cpp#L2421-L2464) 读取首列再计算行到分区的映射。

可沿用 [CompositeRowVector](CompositeRowVector.md) 的部分列物化思路，输出批次持有逻辑 schema、Segment 和所需 pin。支持 Tuple 的 hash、writer 和 final merge 直接读取 part，不支持的表达式只物化所访问的列，普通算子保留完整 RowVector 回退。新版设计已经移除早期的 TupleViewVector 示例，无需把该旧接口当作现有实现。

逐行对比分区号，覆盖多字段顺序、hash 算法、seed、NULL、正负零、NaN、字符串内容、selection、重复和重排行。HashTable 的内部 hash 或 normalized key 不能直接代替 Spark 分区表达式。[Vector 的 0 表示 NULL](../../bolt/common/base/Nulls.h#L38-L52)，Tuple 的 1 表示 NULL，物化时要同时转换位值和位置。

## 13. 分配器与内存仲裁

[MonotonicMemoryResource 和 MonotonicAllocator](../../bolt/common/memory/MemoryResource.h#L111-L190) 依赖 MemoryPool，单次 deallocate 不回收内存。草案中的 BM 包装层还需关联块 ID、已用长度、容量和写入 pin。建议分配结果可表示为 `(blockId, offset, size)`，只在持有 pin 的期间派生裸地址。

| 内容 | 建议的内存策略 |
| --- | --- |
| 不可变 key、Sort 和 Join payload | 按块单调分配 |
| 定长 SUM、AVG | 行内对齐存放 |
| 反复更新的 MAX(VARCHAR) | 可复用或可释放的 buffer |
| ARRAY_AGG、MAP_AGG 等动态状态 | 分段或专用分配，输出时按需整理 |

同一组若连续替换 10,000 次 4 KiB 字符串，单调分配且完全不复用会累计约 39 MiB，最后只保留 4 KiB 有效值。内存评估应同时记录有效、已分配、已 pin 和可回收字节。

[排序后复制到新 block 的 spill 方案](2-row-based-agg.md#L62-L64) 在内存紧张时仍要分配排序和复制空间。应限制单批整理规模、预留工作空间、逐批释放来源并避免重入回收。[HashTable::storeRowPointer](../../bolt/exec/HashTable.cpp#L387-L415) 保存裸行地址。第一版优先允许已封存且脱离活跃哈希表的块被淘汰，活跃表需要先拆除或重建索引，或改用稳定行引用。仅修复行内字符串无法恢复外部索引。

## 14. 复用范围与建议接口

| Tuple 组件 | 可以复用或参考的 Bolt 实现 | 需要补充的部分 |
| --- | --- | --- |
| Layout | [layoutGroup](../../bolt/exec/RowContainer.cpp#L94-L152)、[BmRowLayout](../../bolt/exec/bm/BmRowLayout.cpp#L65-L156) | 独立 layout 计算，描述分散 bitmap，BM schema 同步更新 |
| Segment 和 Block | [SegmentData、BlockRef](../../bolt/exec/bm/BmSegmentTypes.h#L59-L98) | 稳定 ID、跨 chunk 的切片及共享依赖 |
| 批量追加 | [reserveRowsInBatch](../../bolt/exec/bm/BmSegmentCollectionBatch.cpp#L25-L73) | 预计算行外大小，联合 row 和 heap 边界切 part |
| 重载与重定位 | [BmRowBlockLoader](../../bolt/exec/bm/BmRowBlockLoader.cpp#L56-L138)、[BmStringViewRebaser](../../bolt/exec/bm/BmStringViewRebaser.h#L88-L143) | 选择按 part 修复或解析相对 offset |
| 读批次和释放 | [读取会话](../../bolt/exec/bm/BmRowContainerRead.h#L62-L84)、[releaseChunkBlocks](../../bolt/exec/bm/BmSegmentCollectionRelease.cpp#L21-L36) | 下游独立保活、跨 chunk 共享块的最后引用判断 |

建议将布局和存储的公共逻辑放入可供两边使用的底层模块，Aggregate、Operator、Shuffle 适配留在各自模块。避免 `bolt/tuple` 反向依赖整个 `bolt_exec`。以下是单 heap 方案的运行时示意，文件编码独立定义。

```cpp
struct TupleBlock {
  uint32_t id;
  std::shared_ptr<memory::bm::BlockHandle> block;
  uint32_t capacity;
  uint32_t used;
};

struct TupleChunkPart {
  uint32_t rowBlockId;
  uint32_t rowOffset;
  uint32_t rowCount;
  uint32_t heapBlockId; // kNoBlock for an empty heap.
  uint32_t heapOffset;
  uint32_t heapSize;
};

struct TupleChunk {
  uint32_t firstPart;
  uint32_t partCount;
  uint32_t rowCount;
};
```

```text
TupleMetadata   逻辑类型、物理布局、可选的聚合状态描述
TupleSegment    持有 manager、metadata、逻辑块、chunks 和 parts
TupleWriter     decode → 预计算大小 → 预留 → scatter → seal
TupleReader     定位 part → pin → 解析或修复引用 → 扫描
PinnedTupleChunk 持有 Segment 及该批次所有必要的 pin
TupleFileWriter / TupleFileReader   编码、校验、独立恢复
```

建议一个 Segment 依次经历 `Appending → Sealed → Released`。追加期限定单 writer，封存后逻辑内容与布局固定，读取期间可有多个存活批次。pin 和驻留状态按块管理。若需要原地修复派生指针，使用独立同步和 dirty 协议。最后一个读者释放后允许 unpin，最后一个逻辑依赖消失后允许释放块。

## 15. 性能验证与对照组

[当前分支默认启用 grouped layout 和 mono allocator](../../bolt/core/QueryConfig.h#L967-L973)，[storeString](../../bolt/exec/RowContainer.cpp#L598-L625) 已有单调分配路径。基准需要隔离布局、分配器和传输三项收益。

| 组别 | 布局 | 字符串分配 | 输出方式 |
| --- | --- | --- | --- |
| A | Legacy | HashStringAllocator | Columnar |
| B | Grouped | HashStringAllocator | Columnar |
| C | Grouped | Monotonic | Columnar |
| D | Grouped | Monotonic | CompositeRowVector |
| E | Tuple | BM-backed | Tuple |

A/B 比较布局，B/C 比较字符串分配，C/D 比较 Composite 路径，E 与 C、D 比较端到端净收益。若要进一步分离 BM 与传输编码影响，增加相同 Tuple 存储、输出物化为列的对照。使用相同输入、分区数、并行度和内存预算。

- 布局与分离策略观察固定行宽、padding、初始化时间、cycles/row、LLC misses、probe 吞吐。
- 内存观察有效与预留字节、峰值、已 pin 和可回收字节。保留下游旧批次，测量生产者继续输出时的峰值。
- Shuffle 和 spill 分别记录复制字节、写出字节、压缩、重新写回、回收耗时及各阶段 CPU。记录 Final 合并和回退物化成本。
- 覆盖窄表与宽表、高低基数、高低 Join 命中率、长短串、0%/10%/50%/90% NULL、少量和大量分区、小于和大于 LLC 的工作集，以及无 spill、单次和多次 spill。

[WideAggregationLayoutBenchmark](../../bolt/exec/benchmarks/WideAggregationLayoutBenchmark.cpp#L94-L108) 使用 singleAggregation，只能回答部分布局问题。跨算子收益需要另测 Partial → Project → Shuffle → Final。

## 16. 第一阶段验收与后续顺序

[原计划](1-tuple.md#L277-L285) 先不改算子。建议把验收从写出文件扩展到完整往返，验证读端不依赖发送端地址。

```text
多个 RowVector → TupleWriter → TupleSegment
                                 ├── 直接扫描并比对
                                 ├── 多轮 unpin / reclaim / repin 并比对
                                 └── TupleFileWriter → 文件
销毁输入向量、旧 Segment、writer 和全部旧 pin
文件 → TupleFileReader → 新 Segment → RowVector → 独立重建期望值并逐列比对
```

采用原设计的 4 个 BIGINT、4 个 VARCHAR、4 个 DOUBLE，分别指定 0、4、8、12 个 key。期望值可从固定种子重新生成，避免测试本身保留原字符串 buffer。

| 用例 | 检查内容 |
| --- | --- |
| 空输入、单行、多批次 | 行数、顺序、批次边界、空集合 |
| 0/1/7/8/9/16/17 个字段 | 分组边界、空 key、混合 nullable、控制位、字段互不覆盖 |
| 空串、NULL、12/13 B、全内联 | [StringView 内联边界](../../bolt/type/StringView.h#L61-L98)、无 heap、NULL 转换 |
| 同一行多个长串、剩余 40 B 时写 30+50 B | 单 heap 策略不拆行，或多 heap 策略正确记录两块 |
| 多个超大字符串、刚好装满、尾部不足 | 按整行申请大块、没有越界、循环始终推进 |
| 多个 row/heap block 和共享块 | 行只访问一次，跨 part 正确，释放前缀不影响后续块 |
| Dictionary、Constant、selection、重排 | 逻辑行号和字段值保持一致 |
| 未对齐字段、对齐 accumulator、行复用 | stride、位初始化、free/probed、normalized key |
| 只迁移 row、只迁移 heap、同时迁移 | 验证地址实际变化，覆盖再次淘汰和读回 |
| 下游保留旧批次，上游清表重写 | 旧结果稳定，最后一个批次释放后可回收 |
| 独立文件与分区流 | 输入销毁后可读、分区无外部依赖、多个 map 流可合并 |
| 截断、非法 ID 或范围、版本和 schema 不匹配 | 明确拒绝错误文件，覆盖 4 GiB 边界与整数溢出 |
| Spark 与 Presto 的 Partial / Final | 全 NULL、混合 NULL、重复 key、分区号和最终结果对照 |

### 两个优先压力用例

1. 让 row block 为 4 KiB、heap block 为 256 B、每批 1024 行。四列字符串从 0、12、13、32、100、200、300 B 中独立取长度，插入 NULL。强制行块和 heap 块在不同位置切换，检查每一行的所有引用均落入声明范围。
2. 写入并封存后释放 pin，循环十次执行 reclaim、竞争分配、重新 pin、逐字段校验和 unpin。记录 `pinnedResidentBytes`、`reclaimableBytes`、`spillReadCount` 和 `spillWriteCount`。地址复用时要用可控测试办法强制迁移，避免假覆盖。原地 rebase 路径应验证必要的写回，相对 offset 路径应检查只读重载没有因修复指针产生写回。

### 推荐实施顺序

| 阶段 | 范围 | 验收标准 |
| --- | --- | --- |
| 1 | Layout、Segment、Chunk、Part | 多批次写入和扫描正确 |
| 2 | VARCHAR、heap 规划、pin 生命周期 | 多轮迁移和共享块释放正确 |
| 3 | 独立文件读写 | 销毁原始对象后完整往返 |
| 4 | Tuple 分区哈希和独立帧 | 逐行分区号与原路径一致，按流独立读取 |
| 5 | Partial → Shuffle → Final | SUM、AVG 及 NULL 语义与原路径一致 |
| 6 | 内存仲裁和逐批移交 | 有限内存下持续推进，峰值和写放大可解释 |
| 7 | 分离布局、变长状态及更多算子 | 由正确性结果及端到端 benchmark 决定启用范围 |

前三项可以作为不改算子的首个实现范围。当前评审完成了源码核对和布局候选枚举。文中的 Tuple 测试、并发验证和性能测量均为后续验收计划，尚未运行 C++ 测试或 benchmark。
