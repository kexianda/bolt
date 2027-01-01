# Bolt Row 设计

## 动机和设计思路

动机：
Sort/Agg/Join/Windows等算子，逻辑上就是基于行的，按行计算是更cache-friendly
当前RowContainer实现里有如下等等问题：
  - memory layout对计算不是cache-friendly，计算的时候，value/null flag的远离，有cache miss
  - 因为内存分配到原因，不能及时删除Row，数据在内存中堆积不能及时删除。且使用了 HashStringAllocator，但是HashStringAllocator性能不好。
  - Spill / Partitioning 有序列化成本
  - 复杂类型被序列化成二进制，不能直接用来计算，需要反序列化才能进行计算。


新的设计思路：
- 适配现在 Buffer Manager的实现，避免现在bolt中低效的Spill
- 保证每一行的内存在同一个 row block 和 heap block之内
  - 方便及时删除行，降低内存使用，避免数据双份堆积
  - 好处是 unswizzling 成本是O(N), 否则要对每个指针判断范围复杂度是 O(NlogN)
- 支持多种方式编码复杂类型，
  - normal encoding 可以直接基于行用来计算，比如Agg里基于行进行计算。
  - 也可以复用DenseRow的压缩编码，比如join结果里用来shuffle不做计算的payload
- 通过unswizzling和复杂类型编码， partitioning/shuffle 可以不做序列化


## Row Memory Layout Design

Memory Layout调整是为了解决前面提到的问题
- 1. cache-friendly问题：
  - null bits 与value尽量近，或者编码进Accumulator
  - keys 和 payload 物理上可以分离，也可以物理上连接在一起。可以根据算子来选择。
- 2. 复杂类型可以直接计算，支持Agg 的计算，或者压缩编码payload
- 3. 可以直接shuffle无需序列化
- 4. 保证row的数据在同一个 row block 和 heap block 内存块之内，方便算子剔除不需要的row数据。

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
- Row 的 free flag 和可选 probed bit 位于 keys 的最后一个bitmap 的后面，如果byte够用，复用，不够增加一个byte。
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

#### 距离定义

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

#### 布局算法

布局在 RowLayout 构造时计算，运行时通过预先生成的 offset / mask 访问字段。
按物理顺序处理各组，使用该组实际起始 offset 进行计算。
以下算法求每组在给定起始位置下的最优位置，不承诺整行布局的全局最优。

##### 1. 计算不含本组 null byte 的基准布局

使用原有字段顺序、宽度和 alignment，计算字段 offset 以及可复用的 padding 区间。

padding 必须由 RowLayout 统一管理：

- accumulator 内部的 padding 属于 accumulator，不能直接复用。
- 组间 alignment padding 必须有唯一归属，不能被相邻两组重复使用。
- 实现时建议将下一组首字段对齐之前的 padding 归属下一组，作为该组的 leading padding。
- 末尾 row alignment padding 仅在确定最终行尾后评估，不应在布局未完成时假定可用。
- 已分配给控制信息的 byte 不再是可用 padding。

##### 2. 优先复用可用 padding

如果该组存在可用 padding，在这些区间内选择使 `D(b)` 最小的 byte。
距离相同则选择较小的 byte offset，保证布局确定性。

此时字段 offset 不变，也不增加空间。对于固定字段 offset，绝对距离和在中位数区间达到最小；
可以利用这一性质选择每个 padding 区间的候选点，无需逐 byte 扫描整个区间。

##### 3. 没有可用 padding 时插入 null byte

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

##### 示例：8 个紧凑排列的 8-byte 字段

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


### 复杂类型在 Row 里的编码

Row 对复杂类型采用以下布局。
- 采用类似duckdb的方案，目的是方便算子直接按行计算。 但是避免嵌套类型的unswizzling，嵌套类型直接使用offset。
- 对于 join算子，不参与计算的部分，可以考虑复用bolt中的 DenseRow的压缩编码方式。

通过 `RowOptions::complexFormat` 选择整个物理布局的复杂类型编码，[RowLayout](../../bolt/row/RowLayout.h) 在 `complexFormat` 中记录该选择。
默认值 `RowComplexFormat::kNormal` 使用下文布局。`kDenseRow` 为每个复杂字段预留一个 HeapRef，
目前仅支持布局描述，创建含 DenseRow 复杂字段的 RowSegment 时会明确报错。

核心规则是 **ROW 内联，集合外置，集合内部按子列连续存放**。

#### 与 DuckDB TupleData 的设计差异

两者都将 STRUCT 的固定部分递归内联，将列表内容写入 heap，并在列表内部按 STRUCT 的子字段分列。
下面按后文订单示例列出物理编码的差异。

| 位置 | DuckDB TupleData | Bolt Row 设计 | 对读取和空间的影响 |
| --- | --- | --- | --- |
| 行内 ROW，如 shipping | 每层可空布局在开头集中存放有效位图，普通字段紧凑排列 | 每层按最多 8 个字段分组，NULL 位靠近字段，沿用组内对齐规则 | 两者的子字段偏移都能预计算，具体偏移和行宽不同 |
| 行内集合入口 | 存指向 heap 的原生指针，LIST 节点以 64 位元素数开头 | 存 8 B HeapRef，含 32 位块内偏移和 32 位字节数。ARRAY 和 MAP 都把位图标志放入元素数的高位 | ARRAY 头占 4 B，MAP 头占 8 B。两者的元素数分别占 31 位和 30 位 |
| 集合内 NULL 与对齐 | 非空子列保留有效位图，1 表示有效，定宽数据紧跟位图 | 无 NULL 时省略位图，1 表示 NULL，定宽数据按列体相对位置补齐 | 无 NULL 时可省位图，带 NULL 时可能增加 padding |
| 字符串数组，如 shipping.tags | 每项一个 32 位长度，非 NULL 字符串的字节依次存放 | 存 N+1 个 32 位字节偏移和连续字节区 | 偏移表比长度表多 4 B，可直接用相邻两项取出任一字符串 |
| 集合内 ROW，如 items | ROW 有效位图后按 schema 顺序连续写入各子列 | 增加 F+1 个区段偏移和每个子列的标志，F 为字段数 | 读取 qty 可直接跳过变长的 sku 列，代价是额外的区段表和列标志 |
| MAP，如 fees | 复用 LIST(STRUCT(key, value)) 的编码 | 专用头部保存 valueSectionOffset，随后是键列和值列 | 多一个 4 B 偏移即可定位值列，按键查找仍需比较键 |
| 嵌套集合，如 ARRAY(ARRAY(T)) | 每个子列表保留 64 位元素数槽，将子元素合并后递归编码 | 用 N+1 个字节偏移划分独立子节点，各自保存头部及子列 | 可单独定位和复制某个子集合，许多短列表会重复存储头部 |
| heap 块换址后重新 pin | 修复行内 LIST / ARRAY 入口指针，递归处理内联 STRUCT 中的引用 | HeapRef 偏移保持不变，视图改用新的 heapBase，行内非内联 StringView 仍需修复 | 两者均无需逐个修复集合内部元素。Bolt 省去集合入口的指针写回 |

`HeapRef` 本质上也可以看作是指针，只不过在复用了32位用来记录size。

小结一下与duckdb的核心差别:
- 在于 offsets 比 lens 更容易随机定位，不需要线性扫描，方便计算。
- 对于复杂类型，不用指针而是`HeapRef`，本质上也可以看作是指针，只不过复用了无效的高32位，用来记录size。

#### Row Block 中的固定槽

| 逻辑类型 | Row Block | 该行在 Heap Block 中保存的内容 |
| --- | --- | --- |
| 定长标量 | 沿用对应标量槽 | 无 |
| VARCHAR / VARBINARY | StringView | 仅非内联值的字节 |
| ROW / STRUCT | 父级 NULL 位和递归内联的子布局 | 按字段顺序展开子字段的行外数据 |
| ARRAY / MAP | 父级 NULL 位和 8 B HeapRef | 含头部、子列和数据区的完整集合 |

ROW 在父组占一个逻辑字段。其槽宽和对齐由子字段按前述分组算法递归计算。
子布局只含字段、局部 NULL 位和 padding，不重复存放 free flag、probed flag、next 或 rowHeapSize。
子字段偏移相对父槽起点，访问路径上的偏移可以预先相加。父 ROW 为 NULL 时，所有后代均不产生 heap 数据，
读写和重定位都跳过后代。非 NULL 的 ROW 仍可有全部为 NULL 的子字段。

#### 示例：一笔订单在两个 Block 中如何存放
```text
order_id = 1001
shipping = {city: "Shanghai", address: "Caobao Road, Caohejing", tags: ["CN", NULL, "", "VIP"]}
items    = [{sku: "A12", qty: 2}, {sku: "B7", qty: 1}]
fees     = {"tax": 125, "ship": 500}
payments = [100, 200, 325]
```

假设该行的 heap 切片从块内偏移 0 B 开始，按字段顺序紧凑写入。图中省略固定区的 NULL 位和对齐填充。
右侧区间相对 heapBase，单位为字节，左闭右开。

```text
Row Block                                         Heap Block
order_id          1001
shipping
  city            StringView("Shanghai")
  address         StringView(len=22, ptr) ──────► [  0,  22)  "Caobao Road, Caohejing"
  tags            HeapRef{22, 30} ──────────────► [ 22,  26)  header = 0x80000004  // 4 个元素，有 NULL 位图
                                                  [ 26,  27)  null bitmap = 0x02   // tags[1] 为 NULL
                                                  [ 27,  47)  offsets = [0, 2, 2, 2, 5]
                                                  [ 47,  52)  "CNVIP"
items             HeapRef{52, 49} ──────────────► [ 52, 101)  ARRAY(ROW(sku, qty))
fees              HeapRef{101, 35} ─────────────► [101, 136)  MAP(VARCHAR, INTEGER)
payments          HeapRef{136, 16} ─────────────► [136, 140)  header = 3           // 3 个元素，无 NULL 位图
                                                  [140, 152)  int32[3] = [100, 200, 325]
rowHeapSize       152
```
`shipping` 的固定部分直接内联到 Row Block。
tags 在行内只占一个 8 B 的 HeapRef，引用整个数组节点。四个元素共享一张偏移表和一个字符串数据区。
payments 是 ARRAY(INTEGER)，三个定宽元素紧跟在 4 B 数组头之后，无需偏移表。
本行的 `rowHeapSize = 22 + 30 + 49 + 35 + 16 = 152 B`。

#### 引用与地址基准

```cpp
struct HeapRef {
  uint32_t offset;
  uint32_t size;
};
```

`size` 为完整集合的字节数。所有偏移均以字节计，读者从当前物理 Segment 的已 pin part 获得 heapBase。

| 引用 | 相对起点 | 定位方式 |
| --- | --- | --- |
| 运行时 HeapRef | heap block 首地址 | `heapBase + ref.offset`，已含 part 偏移 |
| 文件中的集合引用 | part 的 heap 切片首地址 | `heapBase + part.heapBlockOffset + offsetInPart` |
| MAP 的 values、集合内 ROW 的子列 | 对应 MAP 或 ROW 节点起点 | `nodeBase + sectionOffset` |
| 字符串、二进制或嵌套集合元素 | 所在子列的变长数据区起点 | `dataBase + offsets[i]` |

一个物理行仍只占一个 part。若 key 和 payload 分属两个 Segment，分别使用各自的 part 和 heapBase。
读者持有 pin 期间可以借用子视图。要在 unpin 后保留某个值，必须复制其内容或接管相应块的生命周期。

#### Heap Block 中的 ARRAY 与 MAP

每个非 NULL ARRAY 节点用一个 `uint32_t header` 保存元素数 N 和元素 NULL 位图标志。嵌套 ARRAY 的每一层都遵循同一规则。

```text
 31 30                               0
┌──┬──────────────────────────────────┐
│ B│             count                │
└──┴──────────────────────────────────┘
 B = 1 表示头部后有元素 NULL 位图
```

```cpp
uint32_t header = uint32_t(n) | (hasNulls ? 0x80000000u : 0u);
uint32_t count = header & 0x7fffffffu;
bool hasBitmap = (header & 0x80000000u) != 0;
```

低 31 位覆盖 Bolt `vector_size_t`（int32_t）的全部非负取值。每个非 NULL ARRAY 的头部由 8 B 缩至 4 B，
包括空数组。订单中的 tags、items 和 payments 合计节省 12 B。数组本身为 NULL 时不写头部。

每个非 NULL MAP 的头部从 12 B 缩至 8 B。第一个 uint32_t 的高两位分别标记键列和值列的 NULL 位图，
第二个 uint32_t 保存值列相对于 MAP 节点起点的字节偏移，保留完整的 32 位寻址范围。

```text
 31 30 29                            0
┌──┬──┬───────────────────────────────┐
│ V│ K│             count             │
├──┴──┴───────────────────────────────┤
│          valueSectionOffset         │
└─────────────────────────────────────┘
 K = 1 表示键列有 NULL 位图，V = 1 表示值列有 NULL 位图
```

```cpp
uint32_t header = uint32_t(n) | (keysHaveNulls ? 0x40000000u : 0u)
                              | (valuesHaveNulls ? 0x80000000u : 0u);
uint32_t count = header & 0x3fffffffu;
bool keyBitmap = (header & 0x40000000u) != 0;
bool valueBitmap = (header & 0x80000000u) != 0;
```

MAP 最多包含 2³⁰−1 个键值对，写入前检查上限。例如两个键均有效且有一个值为 NULL 时，
header 为 `0x80000002`。订单中的费用 MAP 节省 4 B，连同三个 ARRAY 共节省 16 B。


每列的位置数都由父节点给出。NULL 集合只置父级 NULL 位，不写 payload；空集合写 N = 0 的合法节点，
仍按类型保留需要的边界项，例如空字符串数组保留一个值为 0 的 offset。

```text
ARRAY(BIGINT)       [header] [bitmap? | pad? | int64[N]]
ARRAY(VARCHAR)      [header] [bitmap? | offsets[N+1] | bytes]
ARRAY(ROW(a,b))     [header] [row bitmap? | sections[3] | column a | column b]
MAP(K,V)            [header | valueSectionOffset] [keys column] [values column]
ARRAY(ARRAY(T))     [header] [bitmap? | offsets[N+1] | ARRAY(T) nodes]
```

子列按以下规则递归编码。所有表项均为 uint32_t，槽宽遵循当前 Row 的标量 ABI。

- **NULL 位图**。有 NULL 时写入 ⌈N / 8⌉ 字节，第 i 项对应第 `i / 8` 字节的 `1 << (i % 8)`，置 1 表示 NULL。
  无位图时所有有效父位置下的元素均非 NULL。未使用的位和 padding 写零。
- **定长列**。每个位置保留一个槽，NULL 槽写零。以列体起点为基准将位图末尾向上对齐到元素对齐要求，
  再写入 N 个定宽值。相对对齐让计长与实际块地址无关。搬迁后实际地址仍可能未对齐，
  元数据和标量默认用安全的 unaligned load/store，仅在满足对齐和类型访问要求时提供连续 typed span。
- **变长列**。VARCHAR、VARBINARY、ARRAY 和 MAP 写 N+1 个偏移及紧随其后的数据区。
  首项为 0，末项等于数据区大小，相邻项之差为元素长度。NULL 项不占数据区。
  字符串直接写原始字节，嵌套集合写完整子节点。按下标读取无需扫描前面的元素。
- **ROW 列**。以可选的 ROW 位图起点为节点起点，无位图时从区段表开始。F 个字段写 F+1 个区段偏移，
  首项指向表后第一列，末项指向节点末尾。各子区段以一个 uint32_t 列标志开始，第 0 位指示该列是否有位图，
  后接列体。每列保留 N 个位置，父 ROW 为 NULL 时不读取对应子值，也不写对应的变长内容。
- **MAP**。keys 从 8 B 头部后开始，values 从 valueSectionOffset 开始，按同一下标配对。
  两列分别应用上述列体规则。键的合法性、比较与重复键处理沿用算子语义。

#### 五个 ARRAY 和 MAP 的内存布局

把五个集合放在同一行，假设本行的 heap 切片从块内偏移 0 B 开始。示例中带 `UL` 的数按 BIGINT
（8 B）存放，普通整数按 INTEGER（4 B）存放，浮点数按 DOUBLE（8 B）存放。
Row Block 中每个集合占一个 8 B 的 HeapRef。下图省略行内 NULL 位等其他字段。

```text
Row Block                         Heap Block（相对 heapBase）
HeapRef{  0, 52} ──────────────► [  0,  52)  ARRAY(BIGINT)
HeapRef{ 52, 53} ──────────────► [ 52, 105)  ARRAY(VARCHAR)
HeapRef{105, 72} ──────────────► [105, 177)  ARRAY(ROW(VARCHAR, INTEGER, DOUBLE))
HeapRef{177, 80} ──────────────► [177, 257)  ARRAY(ARRAY(BIGINT))
HeapRef{257, 54} ──────────────► [257, 311)  MAP(VARCHAR, INTEGER)
rowHeapSize = 311
```

下面每张图从该集合的 `base = heapBase + ref.offset` 重新计数。区间均为左闭右开，单位为字节，下标从 0 开始。

##### 1. 定长数组 ARRAY(BIGINT)

`ARRAY(1UL, 2UL, 3UL, 4UL, 5UL, 6UL)`

```text
      0          4      12     20     28     36     44     52
      ┌──────────┬──────┬──────┬──────┬──────┬──────┬──────┐
      │ header=6 │  1   │  2   │  3   │  4   │  5   │  6   │
      └──────────┴──────┴──────┴──────┴──────┴──────┴──────┘
          4 B                6 × 8 B = 48 B
```

元素均非 NULL，省略位图。第一个 BIGINT 紧跟 4 B 头部，位置 `i` 的地址为 `base + 4 + 8 * i`。
读取时需支持非对齐地址。

##### 2. 含 NULL 的字符串数组 ARRAY(VARCHAR)

`ARRAY("aaaaaa", "bbbbbb", NULL, "dddddd", "eeeeee")`

```text
[ 0,  4)  header = 0x80000005       5 个元素，有 NULL 位图
[ 4,  5)  bitmap = 0x04             bit 2 置位
[ 5, 29)  offsets = [0, 6, 12, 12, 18, 24]
[29, 53)  dataBase = base + 29
          ├─ [29, 35)  "aaaaaa"
          ├─ [35, 41)  "bbbbbb"
          ├─ [41, 41)  NULL
          ├─ [41, 47)  "dddddd"
          └─ [47, 53)  "eeeeee"
```

六个偏移均相对 `dataBase`。下标 2 的两个边界都是 12，NULL 不占字符串字节。
下标 3 的字符串从 `dataBase + 12` 开始，长度为 `18 - 12 = 6 B`。

##### 3. 行数组 ARRAY(ROW(a VARCHAR, b INTEGER, c DOUBLE))

`ARRAY(ROW("aa", 1, 2.0), ROW("bb", 2, 4.0))`

```text
[ 0,  4)  header = 2                两个 ROW 均有效
[ 4, 72)  rowBase = base + 4
          ├─ [ 4, 20)  sections = [16, 36, 48, 68]   表示每列的offset
          ├─ [20, 40)  a: VARCHAR
          │  ├─ [20, 24)  flags = 0
          │  ├─ [24, 36)  offsets = [0, 2, 4]
          │  └─ [36, 40)  bytes = "aabb"
          ├─ [40, 52)  b: INTEGER
          │  ├─ [40, 44)  flags = 0
          │  └─ [44, 52)  int32[2] = [1, 2]
          └─ [52, 72)  c: DOUBLE
             ├─ [52, 56)  flags = 0
             └─ [56, 72)  double[2] = [2.0, 4.0]
```

两个 ROW 共享一张区段表，三个字段各自成列。`sections` 相对 `rowBase`，而 a 列的 `offsets` 相对
`base + 36`。读取第二个 ROW 的 c 字段时，从 `rowBase + sections[2] + 4 + 8 = base + 64`
直接读出 4.0。其中 4 B 跳过列标志，8 B 跳过第一个 DOUBLE。

##### 4. 嵌套数组 ARRAY(ARRAY(BIGINT))

`ARRAY(ARRAY(1UL, 2UL), ARRAY(3UL, 4UL), ARRAY(5UL, 6UL))`

```text
[ 0,  4)  header = 3
[ 4, 20)  offsets = [0, 20, 40, 60]
[20, 80)  dataBase = base + 20
          ├─ [20, 40)  [20, 24) header = 2  │ [24, 40) int64[2] = [1, 2]
          ├─ [40, 60)  [40, 44) header = 2  │ [44, 60) int64[2] = [3, 4]
          └─ [60, 80)  [60, 64) header = 2  │ [64, 80) int64[2] = [5, 6]
```

外层偏移表以 `dataBase` 为起点。每个子数组都有自己的 4 B 头部和 16 B 数据，直接嵌在外层数据区。
例如 `[1][0]` 的地址为 `dataBase + offsets[1] + 4 = base + 44`，读出 3。

##### 5. 值含 NULL 的 MAP(VARCHAR, INTEGER)

`MAP("hello" -> 100, "world" -> 200, "oops" -> NULL)`

```text
[ 0,  4)  header = 0x80000003       3 个键值对，只有值列有 NULL 位图
[ 4,  8)  valueSectionOffset = 38
[ 8, 38)  keys: VARCHAR
          ├─ [ 8, 24)  offsets = [0, 5, 10, 14]
          └─ [24, 38)  bytes = "helloworldoops"
[38, 54)  values: INTEGER
          ├─ [38, 39)  bitmap = 0x04
          ├─ [39, 42)  padding = 00 00 00
          └─ [42, 54)  int32[3] = [100, 200, 0]
```

`valueSectionOffset` 相对 MAP 起点，键偏移表相对 `base + 24`。值列从 `base + 38` 开始，
1 B 位图加 3 B 填充使第一个 INTEGER 距值列起点 4 B。键 `"oops"` 对应下标 2，位图的 bit 2 为 1，
因此值为 NULL。其定宽槽 `[50, 54)` 仍保留并写零。

#### 递归计长、写入和读取

布局构建时为每个字段绑定计长、写入和读取逻辑，并记录内联 ROW 中通往 StringView 和 HeapRef 的路径。
按列和按行写入使用同一套编码规则，处理字典、常量及 selection 时必须逐层映射到实际子元素范围。

- **Option B**。ComputeHeapSizes 按有效父位置递归访问子列。内联 ROW 只累加子字段的行外大小，
  集合计入头部、位图、padding、区段表、偏移表和数据区。定长列按 N 和槽宽计算，变长列遍历长度，
  不复制内容。Build 按整行大小分块。Scatter 在各行预留切片中写入，嵌套节点只推进父节点的内部游标，
  不重复累计 rowHeapSize。检查每个节点及整行的实际终点与预留终点一致。（目前先默认选项，先实现这个）
- **Option A**。在行临时区预留头部和表，写完子区段后回填偏移和长度。扩容期间只保存相对位置。
  整行搬到目标切片后，将行内集合引用加上目标行切片的块内起点，并恢复非内联 StringView。
- **读取**。沿字段路径先检查各级 NULL 位，再按固定槽或 HeapRef 定位。集合视图提供 count、按下标读取、
  子列视图和顺序遍历。[PinnedRowPart::collectionColumn](../../bolt/row/RowSegment.h) 按 HeapRef 获取数组元素列或 MAP 的键列、值列。
  RowColumnView 通过 isNullAt、bytesAt、childAt 和 collectionAt 访问具体值。借用底层数据期间需保留 pin。

计长和偏移运算使用经溢出检查的宽整数，包括 N+1、槽宽乘法和区段末尾。写入前检查 uint32_t、
Bolt 向量长度及分配上限。普通块放不下时按整行申请大块，超过可表示范围则明确报错，不截断或拆行。


#### Row 转 Vector

[RowSegment::toVector](../../bolt/row/RowSegment.cpp) 将一个 chunk 还原为独立的 RowVector。
行号相对整个 chunk，SelectivityVector 的大小须与 chunk 行数相同。选中行按原顺序紧凑输出。
列号按逻辑 schema 从 0 开始，空列列表表示全部列。仅解码指定的列，保留字段名和嵌套类型。

```cpp
auto all = segment.toVector(chunkIndex, pool); // 与 readChunk 等价
const uint32_t columns[] = {2, 0}; // 订单示例中的 items、order_id
auto batch = segment.toVector(chunkIndex, pool, &selectedRows, columns);
```

逐个 part 处理，跳过未选中任何行的 part。当前 part 的入选行共用一份下标，全部入选时按固定步长读取。
遇到 ROW 递归填充子列，ARRAY 和 MAP 还原父级 offsets、sizes 及子向量，保留 NULL 与空集合的区别。

只需要某个集合内的一列时，可直接调用 [RowColumnView::toVector](../../bolt/row/RowComplex.cpp)。
例如已检查 items 非 NULL 并取得其 HeapRef 后，以下代码生成该订单所有商品数量的 INTEGER 向量。

```cpp
auto items = pin.collectionColumn(*itemsType, itemsRef);
auto quantities = items.childAt(1).toVector(pool);
```

两种接口都会复制变长数据到输出向量。返回后可以释放 pin 和 RowSegment，输出向量使用的内存池需保持有效。

### Keys / Payload 分离
- 好处：
在Join / Sort 等算子中， keys 的访问次数往往是远远大于 payload的访问次数
keys在内存布局中，局部性更好，增加CPU Cache命中率。

代码位于 `bolt/row/`，命名空间为 `bytedance::bolt::row`，库目标为 `bolt_row`。

- `bolt::row::RowChunk` 对应 `duckdb::TupleDataChunk`。
- `bolt::row::RowChunkPart` 对应 `duckdb::TupleDataChunkPart`。

算子决定何时追加、扫描和释放数据，RowSegment 管理逻辑块，读写批次持有访问期间所需的 pin。

## Row 的内存分配与地址重定位（unswizzling）

### 设计决策

两种写入路径均按完整行切分 RowChunkPart。默认路径 B 先计算每行 heap 大小，再按列写入。
路径 A 在逐行编码后得到实际大小。每个 part 对应一个 row block 中的一段连续行，
以及至多一个 heap block 中的一段连续数据。一个 chunk 可以包含多个 part。

不采用bmRowContainer的实现，因为该实现里需要为每个非内联指针查找所属区间。设 H 为该 chunk 中基址发生变化的 heap block 数，
单个指针最坏需要 O(H) 次比较。Row 通过 part 直接确定所属块，每个指针的修复为 O(1)。

以下约束适用于每个物理 RowSegment。分离存放的 key 和 payload 各自遵守这些约束。

- 每行恰好属于一个 part。行的固定区不跨 row block，行外数据不跨 heap block。
- 同一行的行外数据按字段写入顺序连续排列，同一 part 的各行按行号连续排列。
  含变长列的布局为每行保存 `rowHeapSize`，part 的 `heapSize` 为这些长度之和。
- 同一 block 可容纳多个 part。任一侧空间不足时结束当前 part，另一侧仍有空间的块可以继续使用。
- 全部字段均为定长、NULL 或内联值的 part 使用 `heapBlockIdx = kNoBlock`，
  `heapSize = 0`，无需分配或 pin heap block。

### 批量写入

两种实现：Option A  / Option B
默认使用 Option B方案，

#### Option A 按行写入

构造 `RowSegment(manager, metadata, sizes, RowWriteMode::kRow)` 选择
[按行写入](../../bolt/row/RowWriter.cpp)。每行先写入固定区，外部字符串依次写入
Segment 复用的临时缓冲区，无需单独扫描长度。首次遇到外部数据时通过 MemoryPool
分配至少 256 KiB，容量不足时按两倍递增到能容纳所需数据，再调用 `reallocate`。
行内指针槽暂存缓冲区内的偏移，扩容移动地址不会影响之前的字段。

整行编码完成后，按实际长度选择 heap block，空间不足就换块并按需切分 part。
将临时缓冲区的有效字节一次复制到最终切片，恢复行内指针。每个外部值经历两次复制，
扩容还可能搬迁已有数据。缓冲区保留峰值容量直到 Segment 析构。下文的 1536 KiB
示例中，A 的临时区增长到 2 MiB，最终 heap 仍只需要 1536 KiB。

启用 JIT 时，首次非空 append 通过 ThrustJITv2 按列类型和字段偏移编译并缓存写行函数。
无 NULL、索引映射为恒等的普通定长列直接加载和存储，布尔、字符串及其他编码调用
编译时选定的类型函数。关闭 JIT 时，使用 Option B 按列写入

#### Option B 按列写入

构造时省略写入模式或指定 `RowWriteMode::kColumn` 选择[按列写入](../../bolt/row/RowSegment.cpp)。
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

[RowAppendBenchmark](../../bolt/row/benchmark/RowAppendBenchmark.cpp) 在 Intel Xeon Platinum 8582C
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
cmake --build --preset conan-release --target bolt_row_append_benchmark --parallel 24
for i in {1..7}; do
  taskset -c 12 _build/Release/bolt/row/benchmark/bolt_row_append_benchmark > "/tmp/row-ab-$i.csv"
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
   对内联 ROW，按预绑定路径检查父级 NULL 位，仅修复有效的非内联 StringView。
   HeapRef 使用块内偏移，重新 pin 后使用新的 heapBase 即可，无需改写集合或遍历其元素。
   只有实际改写 row block 的路径才需要先 MarkDirty。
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

新 Row 的存储层只接收物理布局参数。执行层从每个 `AggregateInfo::function` 直接生成
[`row::RowOptions::Accumulator`](../../bolt/row/RowLayout.h#L30)，其中包含 `size`、`alignment`
和拟新增的 `bool needsNullBit{true}`。这是按槽保存的布局参数，每个分组的可写状态保存在行内。
`RowLayout` 计算各槽的偏移和可选 NULL 位，`RowMetadata`、`RowSegment` 和 `RowsFile`
均不持有执行层对象、函数指针或生命周期回调。聚合函数的绑定和调用见
[按行聚合的执行层与存储层分工](2-row-based-agg.md#执行层与存储层分工)。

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
| `RowOptions::Accumulator` | 单个聚合槽的宽度、对齐及独立 NULL 位需求 |
| `RowLayout` | 字段和聚合槽的物理偏移、NULL 位及行宽 |
| `RowMetadata` | 行类型、布局选项及据此计算的 RowLayout |
| `RowSegment` | 管理 row blocks / heap blocks的生命周期 |
| `RowChunk` | 逻辑扫描批次，类似arrow batch概念，一个bolt::RowVector对应一个RowChunk |
| `RowChunkPart` | 同一个 row block 的连续行，以及至多一个 heap block 的连续切片 |

在 keys 和 payload 分开的场景， keys row 和 payload row 用不同 RowSegment 来管理即可。

`RowSegment` 保存逻辑 BlockHandle。写入和读取期间通过 BufferHandle 持有 pin，
最后一个 pin 释放后，BufferManager 可以回收驻留内存，后续仍可通过 BlockHandle 重新 pin。


```c++
class RowLayout {
  std::vector<RowField> accumulators;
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

struct RowMetadata {
  explicit RowMetadata(RowTypePtr type, RowOptions options = {});

  const RowTypePtr type;
  const RowOptions options;
  const RowLayout layout;
};

// 每个 part 覆盖 count 个完整行。切片偏移均相对于各自的块首。
struct RowChunkPart {
  uint32_t rowBlockIdx;
  uint32_t rowBlockOffset;
  uint32_t count;

  uint32_t heapBlockIdx{kNoBlock};
  uint32_t heapBlockOffset{0};
  uint64_t heapSize{0};
  uintptr_t baseHeapPtr{0}; // 行内指针引用的块基址，仅运行时使用。
};

class RowChunk {
  struct IdxRange {
    uint32_t begin;
    uint32_t end;
  };

  IdxRange  rowPartIds;
  IdxRange  rowBlockIds;
  IdxRange  heapBlockIds;
};

class RowSegment {
  std::shared_ptr<memory::bm::BufferManager> manager_;
  std::shared_ptr<const RowMetadata> meta_;
  std::vector<RowChunk> chunks_;
  std::vector<RowChunkPart> chunkParts_;
  std::vector<std::shared_ptr<memory::bm::BlockHandle>> rowBlocks_;
  std::vector<std::shared_ptr<memory::bm::BlockHandle>> heapBlocks_;
};
```


## 序列化
BufferManager 驱逐本地块后，读回原块使用上面的重新 pin 流程。
[Hash Agg 的算子级 Spill](2-row-based-agg.md#spill) 需要封存组状态并释放原表，即使在本机读回，
也和跨进程传输共用下面的文件偏移约定。文件只记录 part 的行范围和 heap 切片，
不记录运行时的 `baseHeapPtr`。写出时将非内联字符串指针编码为相对该 heap 切片首地址的偏移。
读回时校验偏移和长度都在切片内，用 `heapBase + heapBlockOffset + offsetInPart` 恢复指针，
将 `baseHeapPtr` 初始化为当前块首地址。后续本地重定位仍按块基址差值处理。

当前所有 schema 使用同一种文件格式。footer 以 8 B 的版本标识 `0x1812251605080001` 开头，紧跟 1 B 的 `complexFormat`，
纯标量文件也保留该字段。ARRAY 和 MAP 节点分别使用 4 B 和 8 B 的头部。
当前版本的聚合槽只记录宽度和对齐。支持省略独立 NULL 位时需升级格式，写入 `needsNullBit`，
读旧版本时按 `true` 重建槽布局。聚合重载和编码兼容性由执行层校验。

[RowsFile](../../bolt/row/RowsFile.cpp) 递归写入类型，ROW 保存字段数和字段名，ARRAY 和 MAP 的子类型数量由类型决定。
原生类型用 1 B 的 TypeKind 标识。逻辑类型用 `0xff` 加类型名标识，DECIMAL 再写入各占 1 B 的 precision 和 scale。
DATE 和两种 INTERVAL 按名称恢复。TIMESTAMP WITH TIME ZONE 等无参数自定义类型要求读写两端均已注册。
这些逻辑类型的行内槽位沿用对应物理类型的布局。
读端恢复 schema 后重新计算 RowLayout 并校验 rowStride，拒绝未知版本和编码。

内联 ROW 按有效路径处理字符串。HeapRef 写出时将块内 offset 减去源 part.heapBlockOffset，
读入时加上目标 part.heapBlockOffset，size 保持不变。集合内部的相对偏移表原样传输。
例如源 part 从 0x100 开始，ref.offset 为 0x138，文件记录 0x38。读入目标切片起点 0x200 后，
运行时 ref.offset 为 0x238。读者先校验行切片边界、引用范围、位图和表长、区段偏移单调性、
首末项及子节点范围，再发布视图。落在同一 part 的其他行内的引用也必须拒绝。

下面是可寻址 RowsFile 的逻辑元数据，数组与布局按字段编码。

```cpp
struct FilePart {
  uint32_t rowBlockIdx;
  uint32_t rowBlockOffset;
  uint32_t count;
  uint32_t heapBlockIdx;
  uint32_t heapBlockOffset;
  uint64_t heapSize;
};

struct RowsFileFooter {
  std::vector<uint64_t> rowBlockOffsets;
  std::vector<uint64_t> heapBlockOffsets;
  RowLayout layout;
  std::vector<RowChunk> chunks;
  std::vector<FilePart> parts;
};

struct RowsFile  {
  std::string filePath;
  std::vector<char*> buffers;
  RowsFileFooter footer;
};
```

Shuffle Writer写入时：
- 先写入block，RowsFileFooter里记录block id和文件offset
- block上全部写入之后，写入footer
- 文件最后面8个字节写入footerOffset

Shuffle Reader读出时：
- 先读从文件最后读出 footerOffset，
- 然后构建 RowsFileFooter
- 在依次读出 blocks

### HashFunctionEvaluator 支持

shuffle partition的时候，需要计算hash。
struct HashFunctionEvaluator 支持 Row 的数据结构


## 实现步骤

- [x] 1. 第一步先实现 Row 相关的核心类
  - [RowMetadata / RowLayout](../../bolt/row/RowLayout.h)
  - [RowSegment / RowChunk / RowChunkPart](../../bolt/row/RowSegment.h)
  - [RowsFileFooter / RowsFile](../../bolt/row/RowsFile.h)
  - 先不改算子。


验收测试见 [RowTest.cpp](../../bolt/row/tests/RowTest.cpp)，单独使用 `bolt_new_row_test` 目标。以下命令构建并运行 Debug 单测。

```bash
cmake --build --preset conan-debug --target bolt_new_row_test --parallel 12
_build/Debug/bolt/row/tests/bolt_new_row_test
```

### 复杂类型扩展的验收用例

- 对两种写入模式分别验证定长 ROW 不分配 heap、父 ROW 为 NULL、非空 ROW 的子字段全为 NULL，以及含长字符串和集合的多级 ROW。
- 对照上面的 30 B tags 样例逐字节验证，覆盖空集合、NULL 集合、空字符串、NULL 元素和非对齐读取。
- 检查 MAP 头中键列、值列位图标志的四种组合，覆盖空 MAP、NULL MAP 和键值对数超过 30 位上限的情况。
- 对 ARRAY(ROW)、MAP(VARCHAR, ARRAY(BIGINT)) 及字典、常量和非连续 selection，比较直接读取、还原 RowVector 与原始输入。
- 在非零 part 偏移下强制 heap 换址、跨块重排行和文件往返。校验内联字符串引用、HeapRef 基准及集合内部字节，确认重新 pin 不遍历集合元素。
- 覆盖超大行、计长溢出、截断的区段表、回退的 offsets、越过本行边界的引用及未知文件版本。

### 单 heap 约束的验收用例

- 混合 NULL、内联和外部字符串。空 heap 不申请块，逐行校验游标终点及 part 的总字节数。
- 当前块剩余 40 B，下一行需要 30 B 和 50 B。断言两个值都在新块，同一行仅扫描一次。
- 同一行包含 256 KiB、256 KiB 和 1 MiB 的字符串。断言三者在同一块连续存放，合计 1536 KiB。
- 分别触发 row block 和 heap block 换块，覆盖多个 part 共用一个块且切片偏移非零的情况。
- 仅迁移一个 heap block，检查相应 part 的指针和基址，其他 part 保持不变。
- 再次淘汰、重新 pin 并校验全部内容，覆盖 dirty 写回及基址未变化的路径。
- 将多个 RowVector 批次（4 个 BIGINT、4 个 VARCHAR、4 个 DOUBLE），转为 RowSegment，写到 RowsFile。销毁原始输入和 Segment 后独立读回，逐列比对。
- `allTypesRoundTrip` 在上面的订单样例中补齐除 UNKNOWN、FUNCTION、OPAQUE、VARIANT、INVALID 外的所有 TypeKind。
  日期时间覆盖 DATE、纳秒精度的 TIMESTAMP、两种 INTERVAL，启用 Presto 函数时还覆盖 TIMESTAMP WITH TIME ZONE。
  分别用 DECIMAL(18, 2) 和 DECIMAL(38, 9) 验证短、长小数。
  将 RowVector 写入 RowSegment，unpin 后迁移 heap，重新 pin 并校验收货地址指针。
  写入 RowsFile 并销毁原 Segment，读回 RowSegment 后调用 `toVector`，校验完整 schema 和每列的值。
