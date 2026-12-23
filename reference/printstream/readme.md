# PrintStream —— 独立的调试打印工具

> **本组件与 ink_log 日志库完全独立。**
> 它不使用 ink_log 的任何头文件，也不被 ink_log 使用，可以单独拷贝到任何项目。
> 定位是「开发者调试用的对象检查器」，不是日志库的格式化器，也不适合放进热路径。

## 在 ink_log 仓库中的位置

```
reference/printstream/
├── CMakeLists.txt      独立构建脚本（也可 add_subdirectory）
├── PrintStream.hpp     单头文件实现，只依赖标准库
├── readme.md           本文件
└── test/               19 个可独立运行的示例程序
```

## 两种使用方式

**方式一：直接包含头文件**（零配置，推荐用于临时调试）

```cpp
#include "reference/printstream/PrintStream.hpp"

std::ostringstream os;
PrintStream ps{os};
ps << std::vector<int>{1,2,3} << '\n';
// [1,2,3]
```

**方式二：CMake 集成**

```cmake
# 作为 ink_log 的一部分构建（默认关闭）
cmake -DINK_LOG_BUILD_REFERENCE=ON ..

# 或者独立构建
cmake -S reference/printstream -B build -DPRINTSTREAM_BUILD_EXAMPLES=ON
cmake --build build
```

```cmake
# 在你自己的项目里
add_subdirectory(path/to/ink_log/reference/printstream)
target_link_libraries(your_target PRIVATE PrintStream::PrintStream)
```

## 示例程序

`test/` 下每个 `.cpp` 是独立的可运行示例：

| 文件 | 演示内容 |
|---|---|
| `container.cpp` | 容器、嵌套容器、截断与大小提示 |
| `map_set.cpp` | map / set / multi / unordered |
| `tuple.cpp` | pair、tuple、array |
| `optional.cpp` | optional 的有值与空 |
| `variant.cpp` | variant 的索引与类型名 |
| `smartpointer.cpp` | shared_ptr / weak_ptr / unique_ptr |
| `pointer.cpp` | 裸指针地址 |
| `any.cpp` | any 的类型名 |
| `enum.cpp` | 枚举的类型与底层值 |
| `chrono.cpp` | duration 与时间点 |
| `iterator.cpp` | 迭代器类别 |
| `istream.cpp` | 输入流状态、大小、行数 |
| `costom.cpp` | 用户类型的两种形态（有/无 operator<<） |
| `int.cpp` / `float.cpp` / `bool.cpp` / `string.cpp` | 基础类型 |

## 便捷接口：ps_println（空格 + 换行）

原版用 `operator<<` 链，每个值都要手写分隔符：

```cpp
gout << "value" << ' ' << 42 << ' ' << 3.14 << '\n';
```

新增的 `ps_println` 自动加空格和换行：

```cpp
ps_println("value", 42, 3.14);
// "value" 42 3.14

ps_println("vec", std::vector<int>{1,2,3});
// "vec" [1,2,3]

// 输出到指定流
std::ostringstream os;
ps_println(os, "captured", 99);

// 无参数：只输出换行
ps_println();
```

注意：PrintStream 会给字符串**加引号**（它的设计，用于区分字符串与其他类型），
而 `ink_log::echo` 不加。需要不加引号的行为用 `ink_log::echo`。

示例见 `test/println.cpp`。

## FastPrintStream：零 ostream 版本（最快）

`FastPrintStream.hpp` 保留原版的**全部 concept/requires 分派与格式化逻辑**
（容器递归、tuple 展开、optional/variant、to_chars、格式化选项），
只把底层的 `ostream` 替换成一个直接写字符缓冲区的 `CharSink`。

```cpp
#include "FastPrintStream.hpp"

char buffer[512];
fastps::fprint_to(buffer, sizeof(buffer), "value", 42, 3.14);
// "value" 42 3.14

// 写入 std::string（动态扩容）
std::string line;
fastps::fprint_to(line, "vec", std::vector<int>{1,2,3});

// 写入 FILE*
fastps::fprint(stdout, "to_file", 99);
```

### 为什么快 4 倍

原版每个值都走 `operator<<`，代价在三处：

| 操作 | 成本 |
|---|---:|
| `ostringstream << int` | 25.2 ns |
| `to_chars(int)` 直接 | **1.0 ns** |
| `ostringstream << "value"` | 11.1 ns |
| `string += "value"` | **1.3 ns** |
| `ostringstream` 构造+析构 | 59.2 ns |

差距不在 I/O（`fwrite` 11.9 vs `ofstream` 13.8，只差 2 ns），而在：

1. **locale / num_put facet 查找**：每个数值都要走一遍
2. **流状态检查 + sentry 构造**：每次 `<<` 都有
3. **虚函数分派**：`basic_ostream` 的 `operator<<` 是虚的

`CharSink` 把这三层全部去掉，`operator<<` 直接 `memcpy` 或 `to_chars`。

### 实测对比

`bench/08_echo_vs_printstream.cpp`，参数 `"value"` + `int`，20 轮交替测量：

| 实现 | p10 (ns) |
|---|---:|
| `fputs`（无格式化基线） | 5.6 |
| **`FastPrintStream -> char[]`** | **9.1** |
| `ink_log::to_line`（无 I/O） | 12.8 |
| `FilePrintStream -> /dev/null` | 13.1 |
| `ink_log::echo` | 16.9 |
| `std::println(stdout)` | 28.3 |
| `std::format`（无 I/O） | 34.0 |
| **`PrintStream -> ostringstream`** | **37.3** |
| **`PrintStream -> cout`** | **48.4** |

**FastPrintStream 比原版快 4.1 倍**，比 `ink_log::to_line` 还快 1.4 倍
（后者要做一次 `std::string` 构造与返回）。

### 正确性

18 项输出与原版逐字节一致（`int` / `double` / `string` / `vector` / `map` /
`set` / `tuple` / `optional` / `variant` / 嵌套容器 / 截断标记 / 数值进制与精度）。

差异只有一处已修正：`bool` 原版经 ostream 输出 `1`/`0`，初版写成 `true`/`false`，
已改回 `1`/`0` 保持一致。

### 一个被编译器警告抓到的真实 bug

初版把浮点缓冲从 1024 缩到 128 字节。GCC 的 `-Wstringop-overread`
提示 `[128, 1023]` 越界——`to_chars` 在 scientific + 高精度下输出可能远超 128 字节
（`long double` 可达数百字符）。已改回 1024，但**去掉 `{}` 零初始化**
（原版慢正是因为 1024 字节清零）。

### 边界安全

`CharSink` 用固定缓冲时溢出不越界：

```cpp
char small[8];
fastps::fprint_to(small, sizeof(small), "this is long", 12345);
// 截断到 7 字节 + NUL，不崩溃
```

`fprint_to` 会预留 1 字节补 NUL，可直接用于 `printf("%s")`。

## FilePrintStream：FILE* 版本

`FilePrintStream.hpp` 是本仓库新增的对照实现，用 `FILE*` 替代 `ostream`，
数值走 `to_chars`，跳过 iostream 体系。

```cpp
#include "FilePrintStream.hpp"

FilePrintStream ps{stdout};
ps.print("value", 42, 3.14);     // 参数间空格，末尾换行
ps.print("str", std::string{"abc"});   // 字符串不加引号

// 便捷函数
fprint(stdout, "value", 99);
```

### 两者性能对比

`bench/08_echo_vs_printstream.cpp`，参数 `"value"` + `int`，20 轮交替测量：

| 实现 | p10 (ns) | median (ns) |
|---|---:|---:|
| `fputs`（无格式化基线） | 5.5 | 5.6 |
| `ink_log::to_line`（无 I/O） | 11.8 | 12.1 |
| **`FilePrintStream -> /dev/null`** | **12.7** | **12.9** |
| **`FilePrintStream -> stdout`** | **12.4** | **13.0** |
| `ink_log::echo` | 16.8 | 17.1 |
| `std::println(stdout)` | 28.7 | 29.6 |
| `std::format`（无 I/O） | 31.3 | 32.1 |
| **`PrintStream -> ostringstream`** | **36.3** | **36.8** |
| **`PrintStream -> cout`** | ~48 | ~49 |

（机器空闲时的测量，p10 与 median 几乎一致）

结论：

1. **`PrintStream` 比 `std::format` 慢**（36.3 vs 31.3 p10），不是更快。
   原因：`operator<<` 对每个值都要查 `num_put` facet、检查流状态、虚分派。
2. **换成 FILE* 后快 2.9 倍**（36.3 → 12.7 p10），与 `ink_log::to_line` 持平。
   收益来自跳过 iostream，而不是 FILE* 本身——
   实测 `fwrite` vs `ofstream` 只差 2 ns（11.9 vs 13.8），I/O 层不是瓶颈。
3. 真正的差距在**格式化层**：`to_chars` 比 `operator<<` 快一个数量级。

注：p10 更能反映代码本身的下限成本，median 包含调度抖动。
机器负载不稳时两者差距可达 2 倍，跨机器比较无意义。

## 重要限制

**该头文件包含 `using namespace std;`**（原作者的习惯）。这意味着：

- 只能在独立的调试用翻译单元里包含
- 不要放进生产头文件，会污染所有包含者的命名空间
- 全局对象 `gout`（包装 `std::cout`）同理

如果需要在生产代码里打印复杂对象，用 ink_log 的 `ink_log::echo` 或 `std::format`——

```cpp
// ink_log 的方式：有命名空间，无污染，支持 std::format 体系
ink_log::echo("vec:", std::vector<int>{1, 2, 3});   // vec: [1, 2, 3]
```

GCC 14+ / libstdc++ 的 `std::format("{}", container)` 已原生支持容器，
`PrintStream` 的容器打印能力在标准库里已经具备。

## 性能参考

`bench/08_echo_vs_printstream.cpp` 的实测（-O2，15 轮中位数）：

| 实现 | ns/call |
|---|---:|
| `std::format("value {}", i)` | 71.3 |
| `ink_log::to_line("value", i)` | 25.7 |
| **`PrintStream -> ostringstream`** | **39.9** |
| `std::println(stdout, ...)` | 28.2 |
| `ink_log::echo("value", i)` | 17.2 |
| **`PrintStream -> cout`** | **49.7** |
| `fputs`（无格式化基线） | 5.6 |

`PrintStream` 走 `ostream` 的 `operator<<` 链，比 `std::format` 慢约 40%，
比 `ink_log::echo` 慢约 2 倍。作为调试工具完全够用，但不要放进生产热路径。

---

# 原版文档

以下是原作者的使用说明，保留作为完整参考。

## 概述
`PrintStream`类是`ostream`对象的包装器。它保存了`ostream`对象的指针。

你可以像使用`ostream`对象一样使用`PrintStream`。

`PrintStream`提供了更方便、更强大的格式化功能，支持绝大多数标准库组件的格式化和自定义类型的格式化，使用被包装的ostream对象进行输出。

## 基本用法
1. 包含PrintStream.hpp
2. 通过`ostream`对象构造`PrintStream`对象，例如：`ostringstream oss; PrintStream print_stream {oss}; `
3. 像使用`ostream`对象那样，使用`print_stream`。

`PrintStream.hpp`中已经提供了`PrintStream gout {cout}`，你可以直接使用`gout`。

## 使用示例

### 打印容器
```cpp
#include "../PrintStream.hpp"

#include <deque>
#include <forward_list>
#include <list>
#include <vector>

int main()
{
    const vector a {1, 2, 3, 4, 5, 6, 7, 8, 9};
    forward_list<string> b {"hello", "world", "!"};
    list c {1, 2, 3, 4, 5, 6, 7, 8, 9};
    const deque<list<pair<string, int>>> d {
        {{"hello"s, 1}, {"world"s, 2}},
        { {"fuck"s, 3},  {"life"s, 4}}
    };

    gout << a << '\n';
    gout << std::move(b) << '\n';
    gout << c << '\n';
    gout << d << '\n';
    gout << vector<int> {} << '\n';

    gout.max_print_count(4);
    int arr[] = {1, 2, 3, 4, 5, 6};
    gout << arr << '\n';

    gout.max_print_count(10);
    gout.print_size_threshold(6);
    gout << arr << '\n';
}
```

输出:
```
[<size = 9> 1,2,3,4,...,6,7,8,9]
[hello,world,!]
[<size = 9> 1,2,3,4,...,6,7,8,9]
[[(hello 1),(world 2)],[(fuck 3),(life 4)]]
[]
[<size = 6> 1,2,...,5,6]
[1,2,3,4,5,6]
```

当容器中元素的个数大于m时，打印容器中元素的总数。你可以调用`gout.print_size_threshold(m) `来调整m的大小。

当容器中元素的个数大于n时，只打印n个元素，其余的元素省略，并打印容器中元素的总数。你可以调用`gout.max_print_count(n)`来调整n的大小。

### 打印容器适配器
```cpp
#include "../PrintStream.hpp"

#include <queue>
#include <stack>

int main()
{
    vector v {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12};

    priority_queue pq {less<> {}, v};
    stack s {v};
    queue q {v};

    gout << pq << '\n';
    gout << s << '\n';
    gout << q << '\n';
}

```

结果为
```
[<size = 12> 12,11,7,9,...,4,2,5,3]
[<size = 12> 1,2,3,4,...,9,10,11,12]
[<size = 12> 1,2,3,4,...,9,10,11,12]
```

### 打印tuple
array, pair, tuple，它们能在编译期确定大小，都被视为tuple。

c风格的数组被视为容器。
```cpp
int main()
{
    const tuple<> a;
    const tuple b {1, 3.14, 2023.0F};
    tuple c {make_pair(2.48, "hello"s), make_pair(6.96, "world"s)};
    const array d {1, 2, 3, 4, 5, 6, 7, 8, 9};

    gout << a << '\n';
    gout << b << '\n';
    gout << std::move(c) << '\n';
    gout << d << '\n';
}
```

结果为
```
()
(1 3.14 2023)
((2.48 hello) (6.96 world))
(1 2 3 4 5 6 7 8 9)
```

### 打印map和set
包括multi/unordered的map/set
```cpp

#include "../PrintStream.hpp"

#include <map>
#include <set>
#include <unordered_map>
#include <unordered_set>

struct Foo
{
    int a {};
    int b {};
    Foo() = default;
    Foo(int a, int b) : a {a}, b {b} {}
    bool operator<(const Foo& other) const { return other.a < a && other.b < b; }
    bool operator==(const Foo& other) const { return other.a == a && other.b == b; }
    friend ostream& operator<<(ostream& os, const Foo& foo) { return os << foo.a + foo.b; }
};
void test_map()
{
    const multimap<int, int> a {
        {1, 2},
        {3, 4},
        {1, 2},
        {3, 4}
    };

    map<string, int> b {
        {"hello", 2},
        {"world", 3}
    };

    const unordered_multimap<string, vector<string>> c {
        { "first"s,      {"f", "i", "r", "s", "t"}},
        {"second"s, {"s", "e", "c", "o", "n", "d"}},
        { "third"s,      {"t", "h", "r", "i", "d"}}
    };

    auto hash_to_foo = [](const Foo& f) { return hash<int> {}(f.a) + hash<int> {}(f.b); };

    const map<Foo, int> d {
        {Foo(1, 2), 1},
        {Foo(3, 4), 2},
        {Foo(1, 2), 3},
        {Foo(3, 4), 4}
    };

    const unordered_map<Foo, int, decltype(hash_to_foo)> e {
        {Foo(1, 2), 1},
        {Foo(3, 4), 2},
        {Foo(1, 2), 3},
        {Foo(3, 4), 4}
    };

    gout << map<int, string> {} << '\n';
    gout << a << '\n';
    gout << b << '\n';
    gout << c << '\n';
    gout << d << '\n';
    gout << e << '\n';
}

void test_set()
{
    const set a {1, 2, 3};
    const unordered_multiset b {2, 0, 2, 3};
    const multiset c {
        pair {1, 3.14},
        pair {1, 3.14}
    };
    set<Foo> d {
        Foo {1, 2},
        Foo {3, 4}
    };
    auto hash_to_pfoo = [](const pair<Foo, Foo>& f)
    { return f.first.a + f.first.b + f.second.a + f.second.b; };
    unordered_multiset<pair<Foo, Foo>, decltype(hash_to_pfoo)> e;
    e.insert(pair<Foo, Foo> {
        Foo {1, 2},
        Foo {2, 1}
    });
    e.insert(pair<Foo, Foo> {
        Foo {3, 4},
        Foo {4, 3}
    });
    e.insert(pair<Foo, Foo> {
        Foo {5, 6},
        Foo {6, 5}
    });

    gout << set<int> {} << '\n';
    gout << a << '\n';
    gout << b << '\n';
    gout << c << '\n';
    gout << d << '\n';
    gout << e << '\n';
}

int main()
{
    test_map();
    test_set();
}
```

结果为
```
{}
{1:2,1:2,3:4,3:4}
{hello:2,world:3}
{second:[s,e,c,o,n,d],third:[t,h,r,i,d],first:[f,i,r,s,t]}
{7:2,3:1}
{7:2,3:1}
{}
{1,2,3}
{3,0,2,2}
{(1 3.14),(1 3.14)}
{7,3}
{(11 11),(7 7),(3 3)}
```

### 打印输入流
```cpp
#include "../PrintStream.hpp"

#include <fstream>
#include <iterator>
#include <string>

int main()
{
    ifstream fin {"../istream.cpp"};
    gout << fin << '\n';

    int a {};
    fin >> a;
    gout << fin << '\n';
    fin.clear();

    string buf {istreambuf_iterator {fin}, {}};
    gout << fin << '\n';

    fin.peek();
    gout << fin << '\n';

    fin.clear();
    gout << fin << '\n';

    gout << cin << '\n';
}
```

结果为

```
input stream with state = good, size = 422, line = 27
#include "../PrintStream.hpp"

#include <fstream>
#include <iterator>
#include <string>

int main()
{
    ifstream fin {"../istream.cpp"};
    gout << fin << '\n';

    int a {};
    fin >> a;
    gout << fin << '\n';
    fin.clear();

    string buf {istreambuf_iterator {fin}, {}};
    gout << fin << '\n';

    fin.peek();
    gout << fin << '\n';

    fin.clear();
    gout << fin << '\n';

    gout << cin << '\n';
}

input stream with state = fail

input stream with state = good, size = 0, line = 0

input stream with state = eof

input stream with state = good, size = 0, line = 0

input stream with state = good, This input stream is not seekable.
```
### 打印其它对象
打印optional, any, variant, smart_pointer, chrono, enum, int, float, iterator等的示例，见test文件夹下的相应测试文件。
