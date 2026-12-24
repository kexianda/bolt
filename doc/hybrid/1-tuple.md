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


### 复杂类型在Tuple里的编码

复杂类型存储在Tuple中，不用目前bolt中的序列化方式。
- 采用类似duckdb的方案，目的是方便算子直接按行计算。 但是避免嵌套类型的unswizzling，嵌套类型直接使用offset。
- 对于 join算子，不参与计算的部分，可以考虑复用bolt中的 DenseRow的压缩编码方式。

通过 `TupleOptions::complexFormat` 选择整个物理布局的复杂类型编码，[TupleLayout](../../bolt/tuple/TupleLayout.h) 在 `complexFormat` 中记录该选择。
默认值 `TupleComplexFormat::kNormal` 使用下文布局。`kDenseRow` 为每个复杂字段预留一个 HeapRef，
目前仅支持布局描述，创建含 DenseRow 复杂字段的 TupleSegment 时会明确报错。

核心规则是 **ROW 内联，集合外置，集合内部按子列连续存放**。

#### 与 DuckDB TupleData 的设计差异

对照 DuckDB `dd6785a4687`。Bolt 的变长 ARRAY 对应 DuckDB 的 LIST，DuckDB 的 ARRAY 则有固定基数。
两者都将 STRUCT 的固定部分递归内联，将列表内容写入 heap，并在列表内部按 STRUCT 的子字段分列。
下面按后文订单示例列出物理编码的差异。

| 位置 | DuckDB TupleData | Bolt Tuple 设计 | 对读取和空间的影响 |
| --- | --- | --- | --- |
| 行内 ROW，如 shipping | 每层可空布局在开头集中存放有效位图，普通字段紧凑排列 | 每层按最多 8 个字段分组，NULL 位靠近字段，沿用组内对齐规则 | 两者的子字段偏移都能预计算，具体偏移和行宽不同 |
| 行内集合入口 | 存指向 heap 的原生指针，LIST 节点以 64 位元素数开头 | 存 8 B HeapRef，含 32 位块内偏移和 32 位字节数，节点以 32 位元素数和 32 位 flags 开头 | Bolt 可直接取得完整字节范围，偏移、大小和元素数须检查 32 位上限 |
| 集合内 NULL 与对齐 | 非空子列保留有效位图，1 表示有效，定宽数据紧跟位图 | 无 NULL 时省略位图，1 表示 NULL，定宽数据按列体相对位置补齐 | 无 NULL 时可省位图，带 NULL 时可能增加 padding |
| 字符串数组，如 shipping.tags | 每项一个 32 位长度，非 NULL 字符串的字节依次存放 | 存 N+1 个 32 位字节偏移和连续字节区 | 偏移表比长度表多 4 B，可直接用相邻两项取出任一字符串 |
| 集合内 ROW，如 items | ROW 有效位图后按 schema 顺序连续写入各子列 | 增加 F+1 个区段偏移和每个子列的标志，F 为字段数 | 读取 qty 可直接跳过变长的 sku 列，代价是额外的区段表和列标志 |
| MAP，如 fees | 复用 LIST(STRUCT(key, value)) 的编码 | 专用头部保存 valueSectionOffset，随后是键列和值列 | 多一个 4 B 偏移即可定位值列，按键查找仍需比较键 |
| 嵌套集合，如 ARRAY(ARRAY(T)) | 每个子列表保留 64 位元素数槽，将子元素合并后递归编码 | 用 N+1 个字节偏移划分独立子节点，各自保存头部及子列 | 可单独定位和复制某个子集合，许多短列表会重复存储头部 |
| heap 块换址后重新 pin | 修复行内 LIST / ARRAY 入口指针，递归处理内联 STRUCT 中的引用 | HeapRef 偏移保持不变，视图改用新的 heapBase，行内非内联 StringView 仍需修复 | 两者均无需逐个修复集合内部元素。Bolt 省去集合入口的指针写回 |

以订单的 `shipping.tags = ["CN", NULL, "", "VIP"]` 为例，只计算 heap 中的集合节点。
DuckDB 需要 8 B 元素数、1 B 有效位图、16 B 长度表和 5 B 字符串，共 **30 B**。
Bolt 需要 8 B 头部、1 B NULL 位图、20 B 偏移表和 5 B 字符串，共 **34 B**。
多出的 4 B 让读者可以直接定位 VIP。顺序扫描时，两种格式都只需遍历一次。

以下源码位置相对 DuckDB 的 `src/common/` 目录。

- `types/row/tuple_data_layout.cpp:54–108` 定义行内有效位图、STRUCT 子布局和字段槽宽。
- `types/row/tuple_data_scatter_gather.cpp:55–70, 931–974, 1031–1214` 分别处理集合内字符串、LIST 入口、子列和嵌套集合。
- `types.cpp:1940–1975` 定义 MAP 的键值 STRUCT，`types/row/tuple_data_allocator.cpp:654–688` 处理集合入口和 STRUCT 的指针重定位。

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
  tags            HeapRef{22, 34} ──────────────► [ 22,  26)  count = 4
                                                  [ 26,  30)  flags = 1           // bit 0 = 1，后接元素 NULL 位图
                                                  [ 30,  31)  null bitmap = 0x02  // bit 1 = 1，tags[1] 为 NULL
                                                  [ 31,  51)  offsets = [0, 2, 2, 2, 5]
                                                  [ 51,  56)  "CNVIP"
items             HeapRef{56, 53} ──────────────► [ 56, 109)  ARRAY(ROW(sku, qty))
fees              HeapRef{109, 39} ─────────────► [109, 148)  MAP(VARCHAR, INTEGER)
payments          HeapRef{148, 20} ─────────────► [148, 152)  count = 3
                                                  [152, 156)  flags = 0           // 无元素 NULL 位图
                                                  [156, 168)  int32[3] = [100, 200, 325]
rowHeapSize       168
```
`shipping` 直接内连到tuple里。
tags 在行内只占一个 8 B 的 HeapRef，引用整个数组节点。四个元素共享一张偏移表和一个字符串数据区。
payments 是 ARRAY(INTEGER)，三个定宽元素紧跟在 8 B 数组头之后，无需偏移表。
本行的 `rowHeapSize = 22 + 34 + 53 + 39 + 20 = 168 B`。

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

非 NULL 集合以 `count:u32` 和 `flags:u32` 开头，N = count。ARRAY 的 flags 第 0 位表示元素列有 NULL 位图。
MAP 多写一个 `valueSectionOffset:u32`，flags 第 0、1 位分别表示 keys、values 有位图。其余位保留为 0。
每列的位置数都由父节点给出。NULL 集合只置父级 NULL 位，不写 payload；空集合写 N = 0 的合法节点，
仍按类型保留需要的边界项，例如空字符串数组保留一个值为 0 的 offset。

```text
ARRAY(BIGINT)       [N | flags] [bitmap? | pad? | int64[N]]
ARRAY(VARCHAR)      [N | flags] [bitmap? | offsets[N+1] | bytes]
ARRAY(ROW(a,b))     [N | flags] [row bitmap? | sections[3] | column a | column b]
MAP(K,V)            [N | flags | valueSectionOffset] [keys column] [values column]
ARRAY(ARRAY(T))     [N | flags] [bitmap? | offsets[N+1] | ARRAY(T) nodes]
```

子列按以下规则递归编码。所有表项均为 uint32_t，槽宽遵循当前 Tuple 的标量 ABI。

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
- **MAP**。keys 从 12 B 头部后开始，values 从 valueSectionOffset 开始，按同一下标配对。
  两列分别应用上述列体规则。键的合法性、比较与重复键处理沿用算子语义。

#### 订单示例的四个集合如何寻址

下文的数组下标从 0 开始。集合内偏移从该集合的 HeapRef 所指位置开始计算。

**收件标签 shipping.tags**。数组节点从 `tagsBase = heapBase + 22` 开始，共 34 B。
下表按小端字节序展开。偏移表从块内偏移 31 B 处开始，读取 uint32_t 时需支持非对齐访问。

| Heap Block 区间 | tags 节点内区间 | 内容 | 十六进制字节 |
| --- | --- | --- | --- |
| [22, 26) | [0, 4) | count = 4 | `04 00 00 00` |
| [26, 30) | [4, 8) | flags = 1，存在 NULL 位图 | `01 00 00 00` |
| [30, 31) | [8, 9) | bitmap，仅 bit 1 置位 | `02` |
| [31, 35) | [9, 13) | offsets[0] = 0 | `00 00 00 00` |
| [35, 39) | [13, 17) | offsets[1] = 2 | `02 00 00 00` |
| [39, 43) | [17, 21) | offsets[2] = 2 | `02 00 00 00` |
| [43, 47) | [21, 25) | offsets[3] = 2 | `02 00 00 00` |
| [47, 51) | [25, 29) | offsets[4] = 5 | `05 00 00 00` |
| [51, 53) | [29, 31) | CN | `43 4E` |
| [53, 56) | [31, 34) | VIP | `56 49 50` |

ARRAY 的 `flags` 是 32 位标志字段，bit 0 指示头部后是否存放元素 NULL 位图，其余位保留为 0。
本例 `flags & 1` 为 1，读取偏移表前需跳过 ⌈4 / 8⌉ = 1 B 的位图。具体哪个元素为 NULL 由位图决定。
数组本身是否为 NULL 由 Row Block 中 shipping.tags 的 NULL 位决定。

偏移表中的值均相对字符串数据区 `dataBase = tagsBase + 29 = heapBase + 51`。
下标 1 和 2 都对应空区间 [2, 2)，位图区分了 NULL 和空字符串。
下标 3 对应 [2, 5)，从 `dataBase + 2 = heapBase + 53` 读取 3 B 即可得到 VIP。

**商品明细 items**。两个商品共享一张 ROW 区段表，sku 和 qty 各自连续存放。
两个 ROW 均非 NULL，因此没有 ROW 位图，区段表的起点为 `heapBase + 56 + 8`。

```text
相对 heapBase + 56
[ 0,  8)  count = 2, flags = 0
[ 8, 20)  sections = [12, 33, 45]     相对 ROW 区段表起点
[20, 41)  sku: flags = 0 | offsets = [0, 3, 5] | bytes = "A12B7"
[41, 53)  qty: flags = 0 | int32[2] = [2, 1]
```

读取第二件商品的数量时，先用 `sections[1] = 33` 定位 qty 子列，再跳过 4 B 列标志和第一个 4 B 整数。
从 `heapBase + 56 + 8 + 33 + 4 + 4` 非对齐读取 INTEGER 得到 1。整个过程无需解析 sku 的偏移表或字符串。

**附加费用 fees**。假设写入顺序为 tax、ship。键列和金额列共用两个位置，均无 NULL。

```text
相对 heapBase + 109
[ 0, 12)  count = 2, flags = 0, valueSectionOffset = 31
[12, 31)  keys:   offsets = [0, 3, 7] | bytes = "taxship"
[31, 39)  values: int32[2] = [125, 500]
```

查找运费时，先在 keys 中找到 ship 对应的下标 1，再从 `heapBase + 109 + 31 + 4` 读取 500 分。
已知下标后可以直接定位金额。该格式未保存哈希索引，按键查找仍需比较键。

**付款金额 payments**。三个 INTEGER 均非 NULL，`flags = 0`，省略位图。每个值占 4 B。

```text
相对 heapBase + 148
[ 0,  4)  count = 3
[ 4,  8)  flags = 0
[ 8, 12)  payments[0] = 100
[12, 16)  payments[1] = 200
[16, 20)  payments[2] = 325
```

本例中第 i 个元素的地址为 `heapBase + 148 + 8 + 4 * i`。下标 2 对应块内区间 [164, 168)，读出 325。

整行复制到另一个 heap block 时，只需更新 address 的外部指针和四个 HeapRef 的块内偏移。
四个集合的内部布局保持不变，整个 168 B 切片可一次复制。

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
  子列视图和顺序遍历。[PinnedTuplePart::collectionColumn](../../bolt/tuple/TupleSegment.h) 按 HeapRef 获取数组元素列或 MAP 的键列、值列。
  TupleColumnView 通过 isNullAt、bytesAt、childAt 和 collectionAt 访问具体值。借用底层数据期间需保留 pin。

计长和偏移运算使用经溢出检查的宽整数，包括 N+1、槽宽乘法和区段末尾。写入前检查 uint32_t、
Bolt 向量长度及分配上限。普通块放不下时按整行申请大块，超过可表示范围则明确报错，不截断或拆行。


#### Tuple 转 Vector

[TupleSegment::toVector](../../bolt/tuple/TupleSegment.cpp) 将一个 chunk 还原为独立的 RowVector。
行号相对整个 chunk，SelectivityVector 的大小须与 chunk 行数相同。选中行按原顺序紧凑输出。
列号按逻辑 schema 从 0 开始，空列列表表示全部列。仅解码指定的列，保留字段名和嵌套类型。

```cpp
auto all = segment.toVector(chunkIndex, pool); // 与 readChunk 等价
const uint32_t columns[] = {2, 0}; // 订单示例中的 items、order_id
auto batch = segment.toVector(chunkIndex, pool, &selectedRows, columns);
```

逐个 part 处理，跳过未选中任何行的 part。当前 part 的入选行共用一份下标，全部入选时按固定步长读取。
遇到 ROW 递归填充子列，ARRAY 和 MAP 还原父级 offsets、sizes 及子向量，保留 NULL 与空集合的区别。

只需要某个集合内的一列时，可直接调用 [TupleColumnView::toVector](../../bolt/tuple/TupleComplex.cpp)。
例如已检查 items 非 NULL 并取得其 HeapRef 后，以下代码生成该订单所有商品数量的 INTEGER 向量。

```cpp
auto items = pin.collectionColumn(*itemsType, itemsRef);
auto quantities = items.childAt(1).toVector(pool);
```

两种接口都会复制变长数据到输出向量。返回后可以释放 pin 和 TupleSegment，输出向量使用的内存池需保持有效。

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

两种实现：Option A  / Option B
默认使用 Option B方案，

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
编译时选定的类型函数。关闭 JIT 时，使用 Option B 按列写入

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

仅含原生标量的文件沿用 BTUPLES1。包含复杂类型或逻辑类型的文件使用 BTUPLES2，版本标识后紧跟 1 B 的 complexFormat。
[TuplesFile](../../bolt/tuple/TuplesFile.cpp) 递归写入类型，ROW 保存字段数和字段名，ARRAY 和 MAP 的子类型数量由类型决定。
原生类型用 1 B 的 TypeKind 标识。逻辑类型用 `0xff` 加类型名标识，DECIMAL 再写入各占 1 B 的 precision 和 scale。
DATE 和两种 INTERVAL 按名称恢复。TIMESTAMP WITH TIME ZONE 等无参数自定义类型要求读写两端均已注册。
这些逻辑类型的行内槽位沿用对应物理类型的布局。
读端恢复 schema 后重新计算 TupleLayout 并校验 rowStride，拒绝未知版本和编码。

内联 ROW 按有效路径处理字符串。HeapRef 写出时将块内 offset 减去源 part.heapBlockOffset，
读入时加上目标 part.heapBlockOffset，size 保持不变。集合内部的相对偏移表原样传输。
例如源 part 从 0x100 开始，ref.offset 为 0x138，文件记录 0x38。读入目标切片起点 0x200 后，
运行时 ref.offset 为 0x238。读者先校验行切片边界、引用范围、位图和表长、区段偏移单调性、
首末项及子节点范围，再发布视图。落在同一 part 的其他行内的引用也必须拒绝。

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
后续扩展已支持由上述标量递归组成的 ROW、ARRAY 和 MAP，类型深度上限为 64。
暂不支持顶层为 NULL 的行和变长聚合状态。文件读写要求两端使用相同的
Bolt 标量 ABI。`append` 每次生成一个 chunk，`pinPart` 返回的行和字符串地址仅在持有
pin 时有效，`readChunk` 返回拥有独立数据的 RowVector。

验收测试见 [TupleTest.cpp](../../bolt/tuple/tests/TupleTest.cpp)，构建目标为 `bolt_tuple_test`。

### 复杂类型扩展的验收用例

- 对两种写入模式分别验证定长 ROW 不分配 heap、父 ROW 为 NULL、非空 ROW 的子字段全为 NULL，以及含长字符串和集合的多级 ROW。
- 对照上面的 34 B 样例逐字节验证，覆盖空集合、NULL 集合、空字符串、NULL 元素和非对齐读取。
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
- 将多个 RowVector 批次（4 个 BIGINT、4 个 VARCHAR、4 个 DOUBLE），转为 TupleSegment，写到 TuplesFile。销毁原始输入和 Segment 后独立读回，逐列比对。
- `allTypesRoundTrip` 在上面的订单样例中补齐除 UNKNOWN、FUNCTION、OPAQUE、VARIANT、INVALID 外的所有 TypeKind。
  日期时间覆盖 DATE、纳秒精度的 TIMESTAMP、两种 INTERVAL，启用 Presto 函数时还覆盖 TIMESTAMP WITH TIME ZONE。
  分别用 DECIMAL(18, 2) 和 DECIMAL(38, 9) 验证短、长小数。
  将 RowVector 写入 TupleSegment，unpin 后迁移 heap，重新 pin 并校验收货地址指针。
  写入 TuplesFile 并销毁原 Segment，读回 TupleSegment 后调用 `toVector`，校验完整 schema 和每列的值。
