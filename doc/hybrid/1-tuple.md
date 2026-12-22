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

- 适配现在 Buffer Manager的实现，避免现在bolt中低效的Spill
- partitioning 和 shuffle 避免低效的序列化

## Tuple Memory Layout Design
要点：
- null bits 与value尽量近，或者编码进Accumulator
- keys 和 payload 物理上可以分离，也可以物理上连接在一起。可以根据算子来选择。

Memory Layout:
```text
[optional hash/normalized-key][keys and null bits][probed flag/free flag][optional next pointer][row size]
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

布局在 RowContainer 构造时计算，运行时通过预先生成的 offset / mask 访问字段。
按物理顺序处理各组，使用该组实际起始 offset 进行计算。
以下算法求每组在给定起始位置下的最优位置，不承诺整行布局的全局最优。

#### 1. 计算不含本组 null byte 的基准布局

使用原有字段顺序、宽度和 alignment，计算字段 offset 以及可复用的 padding 区间。

padding 必须由 RowContainer 布局管理：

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

Tuple 内存的pin/unpin/free 交给算子里管理结构去负责。


## Tuple’s allocator

- 用 buffer manager分配内存块(block)。
  - 不可变 grouping keys 适合单调分配， MonotonicAllocatorWrapper 用来快速分配小的String buffer
  - 大字符串单独分配策略 ( >= 256K)
  - 频繁更新扩容的 accumulator 还需要评估旧 buffer 的回收成本。
- Partial Agg输出时的逐批移交，通过cursor记录位置，cursor之前 row block 和 heap block 删除handle减少计数，及时淘汰不用的内存

- ，block作为arena， MonotonicAllocatorWrapper 用来快速分配小的String buffer。

## 类的设计和 API

### classes

各层的职责可以这样对应：

| 层次 | 语义 |
|---|---|
| `TupleLayout` | layout descriptor |
| `TupleMetadata` | types/aggregate/ layout |
| `TupleSegment` | 管理 row blocks / heap blocks的生命周期 |
| `TupleChunk` | 逻辑扫描批次，类似arrow batch概念，一个bolt::RowVector对应一个TupleChunk |
| `TupleChunkPart` | chunk 内一段 rows 到 row / heap block 的映射 |

在 keys 和 payload 分开的场景， keys row 和 payload row 用不同 TupleSegment来管理即可。

`TupleDataSegment` 是 **一段连续写入的行数据的元数据容器**：它把物理存储（row/heap block）和逻辑访问单元（`TupleDataChunk` / `TupleDataChunkPart`）组织在一起，同时负责这一段数据的 pin 状态和生命周期。


```c++
class TupleLayout {
  std::vector<uint32_t> keyOffs;
  std::vector<uint32_t> keyNullsOffs;
  std::vector<uint32_t> payloadOffs;
  std::vector<uint32_t> payloadNullOffs;

  uint32_t probedFlagOff;
  uint32_t rowSizeOff;
  uint32_t nextOff;
};

class TupleMetadata {
  // Shuffle 时 需要序列化
  TupleLayout layout;

  std::vector<TypePtr> types;
  size_t alignment;
}

// row block 与 heap block 的mapping关系
class  TupleChunkPart {
  uint32_t rowBlockIdx;
  uint32_t rowBlockOffset;
  uint32_t heapBlockIdx;
  uint32_t heapBlockOffset;
  void* oldBasePtr;
  void* newBasePtr; // unswizzling 完成之后，newBasePtr赋值给oldBasePtr，newBasePtr设置为空

  uint32_t count; // tuple count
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
  // buffer manager
	const TupleMetadata &meta;
	vector<TupleDataChunk> chunks;
	vector<TupleDataChunkPart> chunkParts;
  std::vector<BufferHandle> rowBlockHandles_;
  std::vector<BufferHandle> heapBlockHandles_;
};
```


## 序列化
Spill实现由 算子和Buffer Manager实现。这里考虑 paritioning/Shuffle场景：


```cpp
strut TuplesFileFooter {
  uint32 rowBlockCount;
  uint32* rowBlockOffsets;
  uint32 heapBlockCount;
  uint32* heapBlockOffsets;
  TupleLayout layout;   //
  TupleChunkPart parts;
  size_t footerOffset;
};

struct TuplesFile  {
  std::string filePath;
  std::vector<char*> buffers;
  TupleFileFooter footer;
};
```

Shuffle Writer写入时：
- 先写入block，TupleFileFooter里记录block id和文件offset
- block上全部写入之后，写入footer
- 文件最后面8个字节写入footerOffset

Shuffle Reader读出时：
- 先读从文件最后读出 footerOffset，
- 然后构建 TuplesFileFooter
- 在依次读出 blocks

### HashFunctionEvaluator 支持

shuffle partition的时候，需要计算hash。
struct HashFunctionEvaluator 支持 Tuple的数据结构


## 实现步骤：

- [] 1. 第一步先实现 Tuple 相关的核心类
  - TupleMetadata/TupleLayout
  - TupleSegment / TupleChunk / TupleChunkPart
  - TuplesFileFooter/TuplesFile

  先不要改算子，先用一个 UT 验收: RowVecotor <bigint, bigint, bigint, bigint, StringView, StringView, StringView, StringView, double, double, double, double>
  多个batch(RowVecotor) 转为 Tuple 格式，然后把 TupleSegment 写到 TuplesFile

- [] // TODO


