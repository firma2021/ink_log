// ink_log 日志库 —— 示例：ink_log::echo（console.log 风格）
// 编译: g++ -std=c++23 -O2 examples/12_print.cpp -o example_print -lpthread

#include "log.hpp"

#include <map>
#include <string>
#include <vector>

int main()
{
    // 参数之间自动加空格，末尾自动换行
    ink_log::echo("hello", 42, 3.14);
    // hello 42 3.14

    ink_log::echo("single value");
    ink_log::echo(123);

    // 容器由 std::format 原生支持
    ink_log::echo("vec:", std::vector<int> {1, 2, 3});
    // vec: [1, 2, 3]

    ink_log::echo("map:", std::map<std::string, int> {{"a", 1}, {"b", 2}});
    // map: {"a": 1, "b": 2}

    // 嵌套结构
    ink_log::echo("nested:", std::vector<std::vector<int>> {{1, 2}, {3}});
    // nested: [[1, 2], [3]]

    // 字符串原样输出，不加引号（与 console.log 一致）
    ink_log::echo("message:", std::string {"a b c"});
    // message: a b c

    // 输出到 stderr
    ink_log::eecho("error:", 500);
    // stderr: error: 500

    // 只要字符串，自行控制输出
    const auto line = ink_log::to_line("a", 1, 2.5);
    ink_log::echo("to_line:", line);
    // to_line: a 1 2.5

    return 0;
}
