bolt::Tuple: 新的行数据结构

动机：
Sort/Agg/Join/Windows等算子，逻辑上就是基于行的，按行计算是更cache-friendly
- 当前RowContainer实现里有如下问题：
  - 不方便支持免序列化的spill和partitioning
  - memory layout对计算不是cache-friendly
  - 使用了 HashStringAllocator，但是HashStringAllocator性能不好

- 计算的时候，更加 Cache-friendly，避免value/null flag的远离。
- 比如parital agg -> partitioning(project)时的复制可以避免，降低peak memory.
- 避免算子之间的行列转换，避免partitioning/shuffle的序列化

设计实现原则：
- 适配现在 Buffer Manager的实现，避免现在bolt中低效的Spill
- 能及时删除行，降低内存使用
- partitioning/shuffle 不做序列化，

## Tuple Memory Layout Design
要点：
- null bits 与value尽量近，或者编码进Accumulator
- keys 和 payload 物理上可以分离，也可以物理上连接在一起。可以根据算子来选择。

Memory Layout:
```text
[optional hash/normalized-key][keys and null bits][probed flag/free flag][optional next pointer][optional rowHeapSize]
[optional payload row pointer(key/payload分离的情况)]
[aligned accumulators groups][dependent columns groups]
[alignment padding]
```

新设计将 null bits 分散到字段附近的算法：
- keys 或 payload（accumulators / dependent columns）都按最多 8 个字段分组。每组使用一个 byte 存放 null bits。
- 如果分组内有alignment padding，把null bits byte放到alignment padding内。
  没有可用 padding 时，插入一个 null byte，使它到组内所有字段的 byte distance 之和最小。
- Tuple 的free flag 和可选 probed bit 位于 keys 的最后一个bitmap 的后面，如果byte够用，复用，不够增加一个byte。
- 把[next same-key row]放到 keys 的最后一个bitmap 的后面。


### 分组与 null bit 映射

keys 和 payload 独立分组，不跨两者的边界。payload 内保持 accumulators 在前、
dependent columns 在后的顺序，允许这两类字段落在同一组中。

每组最多包含 8 个逻辑字段，不重排字段，不拆分 accumulator 的内部存储。
每个 accumulator 整体视为一个字段。

组内第 `i` 个字段对应 bit `i`，其中 `0 <= i < 8`：

```text
nullByte(column) = group.nullByteOffset
nullMask(column) = 1 << i
nullBitOffset(column) = group.nullByteOffset * 8 + i
```

补充规则：

- 不足 8 个字段时，剩余 bits 保留，不分配给下一组的字段。
- non-nullable 字段仍占用组内字段编号，但使用 `nullMask = 0`。
- 建议全组 non-nullable 时省略 null byte；空组不分配 null byte。
- 保留现有语义：bit 为 1 表示 null；新行中 accumulator 初始为 null，keys 和 dependent columns 的初始 null bits 为 0。
- free / probed flags 使用独立元数据描述，不作为字段参与分组和距离计算。

按组取整、keys 与 payload 独立分组可能增加 null bytes 总数；
padding 复用可以抵消部分开销，但不保证新布局一定比旧布局小。

### 距离定义

采用 null byte 到字段**起始 byte**的绝对距离，各字段等权：

```text
D(b) = sum(abs(b - offset[i])), 0 <= i < groupFieldCount
```

其中：
- `b` 为 null byte 相对 row 的 byte offset。
- `offset[i]` 为插入 null byte 并完成 alignment 后，字段的最终起始 offset。
- VARCHAR 等变长字段使用行内描述符的位置，不计算行外数据的距离。
- accumulator 使用整个 accumulator 的起始位置，不对内部成员分别计分。

这里没有采用“到字段所占字节区间的最近距离”。两种定义对较大字段可能产生不同结果，
实现和测试应统一使用上述起始 byte 定义。

### 布局算法

布局在 TupleLayout 构造时计算，运行时通过预先生成的 offset / mask 访问字段。
按物理顺序处理各组，使用该组实际起始 offset 进行计算。
以下算法求每组在给定起始位置下的最优位置，不承诺整行布局的全局最优。

#### 1. 计算不含本组 null byte 的基准布局

使用原有字段顺序、宽度和 alignment，计算字段 offset 以及可复用的 padding 区间。

padding 必须由 TupleLayout 统一管理：

- accumulator 内部的 padding 属于 accumulator，不能直接复用。
- 组间 alignment padding 必须有唯一归属，不能被相邻两组重复使用。
- 实现时建议将下一组首字段对齐之前的 padding 归属下一组，作为该组的 leading padding。
- 末尾 row alignment padding 仅在确定最终行尾后评估，不应在布局未完成时假定可用。
- 已分配给控制信息的 byte 不再是可用 padding。

#### 2. 优先复用可用 padding

如果该组存在可用 padding，在这些区间内选择使 `D(b)` 最小的 byte。
距离相同则选择较小的 byte offset，保证布局确定性。

此时字段 offset 不变，也不增加空间。对于固定字段 offset，绝对距离和在中位数区间达到最小；
可以利用这一性质选择每个 padding 区间的候选点，无需逐 byte 扫描整个区间。

#### 3. 没有可用 padding 时插入 null byte

对于 `m` 个字段，枚举组首、字段之间和组尾的 `m + 1` 个插入边界，最多 9 个：

1. 在该边界插入一个 null byte。
2. 重新计算后续字段的 offset 和 alignment。
3. 如果插入产生新的 alignment 间隙，允许 null byte 在保持这些字段 offset 不变的合法空闲区间内移动，并取距离最小的位置。
4. 使用最终字段 offset 计算 `D(b)`。
5. 选择距离最小的候选；距离相同时优先选择本组结束位置较小的候选，再选择较小的 null byte offset。

本组结束位置作为局部空间开销的比较依据，最终仍需重新计算后续组、行尾元数据和行 alignment。
一个新增 null byte 可能带来多个 byte 的对齐开销。

不能直接使用插入前字段 offset 的中位数决定位置：
中位数结论要求字段位置固定，而插入 byte 可能移动后续字段。

#### 示例：8 个紧凑排列的 8-byte 字段

```text
插入前：
字段       F0  F1  F2  F3  F4  F5  F6  F7
offset      0   8  16  24  32  40  48  56

插入后：
布局       [F0][F1][F2][F3][N][F4][F5][F6][F7]
字段       F0  F1  F2  F3   N  F4  F5  F6  F7
offset      0   8  16  24  32  33  41  49  57
```

该示例中 null byte 位于 offset 32，组大小从 64 增至 65 bytes。
如果这些字段是要求 8-byte alignment 的 accumulators，`F4` 必须移动到 offset 40，
需要按重新对齐后的布局计算距离与空间开销。


### Keys / Payload 分离
- 好处：
在Join / Sort 等算子中， keys 的访问次数往往是远远大于 payload的访问次数
keys在内存布局中，局部性更好，增加CPU Cache命中率。

namespace 是 bytedance::bolt
文件路径是 bolt/tuple/

bolt::tuple::TupleChunk  对应duckdb::TupleDataChunk
bolt::tuple::TupleChunkPart 对应duckdb::TupleDataChunkPart

算子决定何时追加、扫描和释放数据，TupleSegment 管理逻辑块，读写批次持有访问期间所需的 pin。

## Tuple 的 heap 分配与地址重定位（unswizzling）

### 设计决策

两种写入路径均按完整行切分 TupleChunkPart。默认路径 B 先计算每行 heap 大小，再按列写入。
路径 A 在逐行编码后得到实际大小。每个 part 对应一个 row block 中的一段连续行，
以及至多一个 heap block 中的一段连续数据。一个 chunk 可以包含多个 part。

不采用bmRowContainer的实现，因为该实现里需要为每个非内联指针查找所属区间。设 H 为该 chunk 中基址发生变化的 heap block 数，
单个指针最坏需要 O(H) 次比较。Tuple 通过 part 直接确定所属块，每个指针的修复为 O(1)。

以下约束适用于每个物理 TupleSegment。分离存放的 key 和 payload 各自遵守这些约束。

- 每行恰好属于一个 part。行的固定区不跨 row block，行外数据不跨 heap block。
- 同一行的行外数据按字段写入顺序连续排列，同一 part 的各行按行号连续排列。
  含变长列的布局为每行保存 `rowHeapSize`，part 的 `heapSize` 为这些长度之和。
- 同一 block 可容纳多个 part。任一侧空间不足时结束当前 part，另一侧仍有空间的块可以继续使用。
- 全部字段均为定长、NULL 或内联值的 part 使用 `heapBlockIdx = kNoBlock`，
  `heapSize = 0`，无需分配或 pin heap block。

### 批量写入

#### Option A 按行写入

构造 `TupleSegment(manager, metadata, sizes, TupleWriteMode::kRow)` 选择
[按行写入](../../bolt/tuple/TupleRowWriter.cpp)。每行先写入固定区，外部字符串依次写入
Segment 复用的临时缓冲区，无需单独扫描长度。首次遇到外部数据时通过 MemoryPool
分配至少 256 KiB，容量不足时按两倍递增到能容纳所需数据，再调用 `reallocate`。
行内指针槽暂存缓冲区内的偏移，扩容移动地址不会影响之前的字段。

整行编码完成后，按实际长度选择 heap block，空间不足就换块并按需切分 part。
将临时缓冲区的有效字节一次复制到最终切片，恢复行内指针。每个外部值经历两次复制，
扩容还可能搬迁已有数据。缓冲区保留峰值容量直到 Segment 析构。下文的 1536 KiB
示例中，A 的临时区增长到 2 MiB，最终 heap 仍只需要 1536 KiB。

启用 JIT 时，首次非空 append 通过 ThrustJITv2 按列类型和字段偏移编译并缓存写行函数。
无 NULL、索引映射为恒等的普通定长列直接加载和存储，布尔、字符串及其他编码调用
编译时选定的类型函数。关闭 JIT 时使用按列预绑定的函数。

#### Option B 按列写入

构造时省略写入模式或指定 `TupleWriteMode::kColumn` 选择[按列写入](../../bolt/tuple/TupleSegment.cpp)。
沿用 DuckDB 的 [ComputeHeapSizes → Build → Scatter]
顺序。三个阶段使用同一组逻辑行号和 selection。

1. **ComputeHeapSizes**。将批次内的 `heapSizes[i]` 初始化为 0，按列累计每一行需要的
   行外字节数。VARCHAR 跳过 NULL 和内联值，读取其余 StringView 的长度，无需复制字符串。
   复杂类型使用与实际写入一致的编码大小。累计时检查溢出和单行大小上限。
2. **Build**。先按 chunk 剩余行数和 row block 剩余空间确定候选行数。若一行固定区都放不下，
   切换 row block。若当前 heap 放不下候选首行的行外数据，申请
   `max(defaultHeapBlockSize, heapSizes[first])` 字节的新块。取 heap 能容纳的最长完整行前缀
   构成 part，预留对应的 row 和 heap 切片，继续处理剩余行。零长度行可以直接纳入前缀，
   不为其单独申请块。
3. **Scatter**。为每行计算固定行地址和独立的 heap 写入游标。按列写入时，
   每个非内联字符串直接复制到该行游标，设置行内 StringView 并推进游标。
   首次写入时把当前块首地址保存到每个非空 part 的 `baseHeapPtr`。
   写完后检查每行实际使用的字节数等于预留长度。

对 part 内的局部行号 `i`，固定行步长 `rowStride` 包含固定前缀和对齐开销。
`rowBlockOffset` 指向第一行的行体，所有 offset 均以字节计。非空 heap 的初始地址如下。

```text
row[i]           = rowBase + part.rowBlockOffset + i * rowStride
heapStart[0]     = heapBase + part.heapBlockOffset
heapStart[i + 1] = heapStart[i] + rowHeapSize[i]
```

例如 H0 还剩 40 B，下一行包含 30 B 和 50 B 两个非内联字符串。先为整行预留 80 B，
两个字符串都写入 H1，H0 剩余的 40 B 不再用于该行。

若默认块大小为 256 KiB，一行的 A、B、C 分别为 256 KiB、256 KiB 和 1 MiB，
整行需要 1536 KiB。直接申请一个能容纳整行的超大块，三个字段各复制一次。

```text
Row block    [ StringView A | StringView B | StringView C ]
                  |              |              |
Heap block   [ A 256 KiB    | B 256 KiB    | C 1024 KiB         ]
offset       0              256 KiB        512 KiB          1536 KiB
```

#### A 与 B 的写入性能

[TupleAppendBenchmark](../../bolt/tuple/benchmarks/TupleAppendBenchmark.cpp) 在 Intel Xeon Platinum 8582C
上使用 Spark Release、静态链接、LLVM JIT，单线程绑定 CPU 12。每种输入在独立 Segment
上先预热一个批次，再计时多次 append。计时包含解码、块分配、写入和元数据维护，
不含输入生成、首次编译、读回和析构。每个进程交替顺序测量 A、B 各 11 次取中位数，
下表再对 7 个独立进程取中位数。每批 2048 行，超大行每批 4 行。
定长列交替使用 BIGINT 和 DOUBLE。重复输入复用同一批，轮换输入逐批读取不同的预生成向量。

| 每行数据 | 重复 A ns/行 | 重复 B ns/行 | 轮换 A ns/行 | 轮换 B ns/行 | 轮换耗时 A/B |
|---|---:|---:|---:|---:|---:|
| 8 定长 | 27.92 | 47.97 | 28.80 | 48.23 | 0.60 |
| 64 定长 | 58.00 | 219.49 | 66.97 | 219.21 | 0.31 |
| 8 定长 + 4 × 8 B 内联 | 46.97 | 56.74 | 52.66 | 61.04 | 0.86 |
| 8 定长 + 4 × 32 B | 157.39 | 144.84 | 163.81 | 148.33 | 1.10 |
| 同上，字符串 25% NULL | 139.49 | 134.12 | 100.22 | 134.23 | 0.75 |
| 8 定长 + 4 × 256 B | 144.62 | 352.05 | 147.60 | 351.78 | 0.42 |
| 48 定长 + 16 × 32 B | 702.79 | 612.99 | 549.05 | 613.61 | 0.89 |
| 256 KiB + 256 KiB + 1 MiB | 433810 | 306173 | 443659 | 289986 | 1.53 |

A 在定长宽表上有稳定优势，但首次编译成本需要足够多的行分摊。64 定长列首次 append
中位耗时 A 为 21.48 ms，B 为 0.46 ms，按轮换输入的差值估算，约需再写 13.8 万行
才能抵消首批差距。相同类型和偏移可复用编译结果，基准中的 4 个 8 定长加 4 字符串用例
共享一个 JIT 函数，只有首个用例计入该函数的首次编译。

轮换输入时，超大行的 A/B 在 1.41 到 1.79 之间。混合宽表的 A/B 在 0.77 到 1.18 之间，
256 B 字符串的 A/B 在 0.39 到 1.01 之间。混合列结果对输入和运行环境敏感。
保留 B 为默认路径，长时间复用布局的定长宽表可显式选择 A。测试范围仅含当前支持的标量类型。

复现命令如下，CPU 编号可按机器调整。

```bash
make benchmarks-build-spark BOLT_CONAN_CONFIGURE_ONLY=1 CONAN_PERF_OPTIONS= CONAN_OVERRIDE=--no-remote BOLT_TEST_LINKAGE=static
cmake --build --preset conan-release --target bolt_tuple_append_benchmark --parallel 24
for i in {1..7}; do
  taskset -c 12 _build/Release/bolt/tuple/bolt_tuple_append_benchmark > "/tmp/tuple-ab-$i.csv"
done
```

### 重新 pin 与 unswizzling

运行时保留原生 StringView。`part.baseHeapPtr` 表示行内指针当前引用的 **heap block 首地址**。
重新 pin 取得的 `newBase` 只在本次访问期间使用。


1. Pin 当前 part 的 row block，按步长重建行地址。空 heap 直接跳过。其余 part 通过
   `heapBlockIdx` pin 对应的 heap block。基址未变时跳过整个 part 的字段修复。
2. 基址变化时，在改写之前对 **row block** 调用
   [BufferManager::MarkDirty](../../bolt/common/memory/bm/BufferManager.h#L99-L101)。
   Bolt 允许丢弃已有磁盘副本的干净块。漏掉这一步会使下次重载得到旧指针，而元数据已经更新。
3. 仅遍历该 part 的变长列及其覆盖的行。跳过 NULL 和内联字符串。对非内联字符串，
   用整数地址计算块内偏移，保留长度和前缀，只改写指针槽位。旧地址仅用于计算，不能解引用。
   复杂类型按其物理表示修复引用。
4. 全部修复完成后设置 `part.baseHeapPtr = newBase`，再向读者发布行地址。
   同一 chunk 的并发扫描必须串行执行基址比较、修复和更新，并遵守
   [Bolt BM 的线程约束](../../bolt/common/memory/bm/Usage.md#L339-L351)。

```text
oldBase = 0x1000     oldPtr = 0x1180     part.heapBlockOffset = 0x100
newBase = 0x5000     offset = 0x180      newPtr = 0x5180
newPtr  = newBase + (oldPtr - oldBase)
```

这里的 offset 已经包含 part 在块内的偏移，无需再加一次 `heapBlockOffset`。
对 P 个 part、V 个变长列、基址发生变化的 part 合计 N 行，普通字符串的重定位工作量为
O(P + N × V)，不含 pin、I/O 和构建行地址的成本。

### 聚合状态与输出移交

不可变 grouping keys 可以直接使用上述单调分配策略。可变 accumulator 在更新期间由聚合函数
管理其外部内存。第一阶段只处理定长状态。后续支持变长状态时，若同一物理行还引用 key heap，
封存时需将 key 和导出的状态一起按整行重新规划，或把 payload 放入独立 Segment。
不能给同一范围的行追加第二个扫描 part 来表示另一个 heap。

Partial Agg 输出 cursor 记录消费进度。读者持有 pin 期间不得复用或释放数据。
只有当后续 part、writer 和下游都不再引用一个块时，才释放该块的逻辑引用，保持其他块的索引稳定。

## 类的设计和 API

### classes

各层的职责可以这样对应：

| 层次 | 语义 |
|---|---|
| `TupleLayout` | layout descriptor |
| `TupleMetadata` | types/aggregate/ layout |
| `TupleSegment` | 管理 row blocks / heap blocks的生命周期 |
| `TupleChunk` | 逻辑扫描批次，类似arrow batch概念，一个bolt::RowVector对应一个TupleChunk |
| `TupleChunkPart` | 同一个 row block 的连续行，以及至多一个 heap block 的连续切片 |

在 keys 和 payload 分开的场景， keys row 和 payload row 用不同 TupleSegment来管理即可。

`TupleSegment` 保存逻辑 BlockHandle。写入和读取期间通过 BufferHandle 持有 pin，
最后一个 pin 释放后，BufferManager 可以回收驻留内存，后续仍可通过 BlockHandle 重新 pin。


```c++
class TupleLayout {
  std::vector<uint32_t> keyOffs;
  std::vector<uint32_t> keyNullsOffs;
  std::vector<uint32_t> payloadOffs;
  std::vector<uint32_t> payloadNullOffs;

  uint32_t probedFlagOff;
  uint32_t rowStride;
  std::optional<uint32_t> rowHeapSizeOff; // 纯定长布局可省略。
  std::vector<uint32_t> variableColumns;
  uint32_t nextOff;
};

class TupleMetadata {
  // Shuffle 时 需要序列化
  TupleLayout layout;

  std::vector<TypePtr> types;
  size_t alignment;
};

// 每个 part 覆盖 count 个完整行。切片偏移均相对于各自的块首。
struct TupleChunkPart {
  uint32_t rowBlockIdx;
  uint32_t rowBlockOffset;
  uint32_t count;

  uint32_t heapBlockIdx{kNoBlock};
  uint32_t heapBlockOffset{0};
  uint64_t heapSize{0};
  uintptr_t baseHeapPtr{0}; // 行内指针引用的块基址，仅运行时使用。
};

class TupleChunk {
  struct IdxRange {
    uint32_t begin;
    uint32_t end;
  };

  IdxRange  tuplePartIds;
  IdxRange  rowBlockIds;
  IdxRange  heapBlockIds;
};

class TupleSegment {
  std::shared_ptr<memory::bm::BufferManager> manager_;
  std::shared_ptr<const TupleMetadata> meta_;
  std::vector<TupleChunk> chunks_;
  std::vector<TupleChunkPart> chunkParts_;
  std::vector<std::shared_ptr<memory::bm::BlockHandle>> rowBlocks_;
  std::vector<std::shared_ptr<memory::bm::BlockHandle>> heapBlocks_;
};
```


## 序列化
本地 spill 使用上面的重新 pin 流程。跨进程传输时，文件只记录 part 的行范围和 heap 切片，
不记录运行时的 `baseHeapPtr`。写出时将非内联字符串指针编码为相对该 heap 切片首地址的偏移。
读回时校验偏移和长度都在切片内，用 `heapBase + heapBlockOffset + offsetInPart` 恢复指针，
将 `baseHeapPtr` 初始化为当前块首地址。后续本地重定位仍按块基址差值处理。

下面是可寻址 TuplesFile 的逻辑元数据，数组与布局按字段编码。

```cpp
struct FilePart {
  uint32_t rowBlockIdx;
  uint32_t rowBlockOffset;
  uint32_t count;
  uint32_t heapBlockIdx;
  uint32_t heapBlockOffset;
  uint64_t heapSize;
};

struct TuplesFileFooter {
  std::vector<uint64_t> rowBlockOffsets;
  std::vector<uint64_t> heapBlockOffsets;
  TupleLayout layout;
  std::vector<TupleChunk> chunks;
  std::vector<FilePart> parts;
};

struct TuplesFile  {
  std::string filePath;
  std::vector<char*> buffers;
  TuplesFileFooter footer;
};
```

Shuffle Writer写入时：
- 先写入block，TuplesFileFooter里记录block id和文件offset
- block上全部写入之后，写入footer
- 文件最后面8个字节写入footerOffset

Shuffle Reader读出时：
- 先读从文件最后读出 footerOffset，
- 然后构建 TuplesFileFooter
- 在依次读出 blocks

### HashFunctionEvaluator 支持

shuffle partition的时候，需要计算hash。
struct HashFunctionEvaluator 支持 Tuple的数据结构


## 实现步骤

- [x] 1. 第一步先实现 Tuple 相关的核心类
  - [TupleMetadata / TupleLayout](../../bolt/tuple/TupleLayout.h)
  - [TupleSegment / TupleChunk / TupleChunkPart](../../bolt/tuple/TupleSegment.h)
  - [TuplesFileFooter / TuplesFile](../../bolt/tuple/TuplesFile.h)
  - 先不改算子。

第一步支持普通标量列（含 VARCHAR 和 VARBINARY），预留定长 accumulator 槽位。
暂不支持复杂类型、顶层为 NULL 的行和变长聚合状态。文件读写要求两端使用相同的
Bolt 标量 ABI。`append` 每次生成一个 chunk，`pinPart` 返回的行和字符串地址仅在持有
pin 时有效，`readChunk` 返回拥有独立数据的 RowVector。

验收测试见 [TupleTest.cpp](../../bolt/tuple/tests/TupleTest.cpp)，构建目标为 `bolt_tuple_test`。

### 单 heap 约束的验收用例

- 混合 NULL、内联和外部字符串。空 heap 不申请块，逐行校验游标终点及 part 的总字节数。
- 当前块剩余 40 B，下一行需要 30 B 和 50 B。断言两个值都在新块，同一行仅扫描一次。
- 同一行包含 256 KiB、256 KiB 和 1 MiB 的字符串。断言三者在同一块连续存放，合计 1536 KiB。
- 分别触发 row block 和 heap block 换块，覆盖多个 part 共用一个块且切片偏移非零的情况。
- 仅迁移一个 heap block，检查相应 part 的指针和基址，其他 part 保持不变。
- 再次淘汰、重新 pin 并校验全部内容，覆盖 dirty 写回及基址未变化的路径。
- 将多个 RowVector 批次（4 个 BIGINT、4 个 VARCHAR、4 个 DOUBLE），转为 TupleSegment，写到 TuplesFile。销毁原始输入和 Segment 后独立读回，逐列比对。
