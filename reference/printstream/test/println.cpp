// ps_println：参数间空格 + 末尾换行
// 与原版 operator<< 的区别：不需要手写分隔符

#include "../PrintStream.hpp"

#include <sstream>
#include <string>
#include <vector>

int main()
{
    // 基本：参数间空格，末尾换行
    ps_println("value", 42, 3.14);

    // 字符串会加引号（PrintStream 的设计，用于区分字符串与其他类型）
    ps_println("str", std::string {"a b"});

    // 容器自动截断
    ps_println("vec", std::vector<int> {1, 2, 3});

    // 输出到指定流
    std::ostringstream os;
    ps_println(os, "captured", 99);
    std::printf("[oss] %s", os.str().c_str());

    // 无参数：只输出换行
    ps_println();

    // 对照：原版 operator<< 需要自己写空格
    gout << "manual" << ' ' << 42 << '\n';
}
