// FastPrintStream：PrintStream 的零 ostream 版本
// 保留原版的全部 concept/requires 分派与格式化逻辑，只替换输出层

#include "../FastPrintStream.hpp"

#include <map>
#include <optional>
#include <set>
#include <string>
#include <tuple>
#include <variant>
#include <vector>

int main()
{
    char buffer[512];

    // 基础类型
    fastps::fprint_to(buffer, sizeof(buffer), "int", 42);
    std::printf("%s", buffer);

    fastps::fprint_to(buffer, sizeof(buffer), "float", 3.14);
    std::printf("%s", buffer);

    // 字符串（PrintStream 会加引号）
    fastps::fprint_to(buffer, sizeof(buffer), "str", std::string {"abc"});
    std::printf("%s", buffer);

    // 容器（自动截断）
    fastps::fprint_to(buffer, sizeof(buffer), "vec", std::vector<int> {1, 2, 3});
    std::printf("%s", buffer);

    fastps::fprint_to(buffer, sizeof(buffer), "big",
                      std::vector<int> {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11});
    std::printf("%s", buffer);

    // map / set / tuple
    fastps::fprint_to(buffer, sizeof(buffer), "map",
                      std::map<std::string, int> {{"a", 1}, {"b", 2}});
    std::printf("%s", buffer);

    fastps::fprint_to(buffer, sizeof(buffer), "set", std::set<int> {3, 1, 2});
    std::printf("%s", buffer);

    fastps::fprint_to(buffer, sizeof(buffer), "tuple", std::tuple<int, double> {1, 2.5});
    std::printf("%s", buffer);

    // optional / variant
    fastps::fprint_to(buffer, sizeof(buffer), "opt", std::optional<int> {7});
    std::printf("%s", buffer);

    fastps::fprint_to(buffer, sizeof(buffer), "var",
                      std::variant<int, std::string> {std::string {"v"}});
    std::printf("%s", buffer);

    // 写入 std::string
    std::string line;
    fastps::fprint_to(line, "to_string", 99);
    std::printf("%s", line.c_str());

    // 写入 FILE*
    fastps::fprint(stdout, "to_file", 7);

    // 数值格式控制（直接操作 sink：注意需自行补 NUL）
    {
        char num[64];
        fastps::CharSink sink {num, sizeof(num) - 1};
        fastps::FastPrintStream<fastps::CharSink> ps {sink};
        ps.int_base(16) << 255 << '\n';
        num[sink.size()] = '\0';
        std::printf("hex base: %s", num);
    }
    {
        char num[64];
        fastps::CharSink sink {num, sizeof(num) - 1};
        fastps::FastPrintStream<fastps::CharSink> ps {sink};
        ps.float_precision(3) << 3.14159 << '\n';
        num[sink.size()] = '\0';
        std::printf("precision: %s", num);
    }

    // 溢出保护：缓冲区不足时不越界
    {
        char small[8];
        const auto n = fastps::fprint_to(small, sizeof(small), "this is long", 12345);
        std::printf("overflow test: wrote %zu bytes into 8-byte buffer (truncated, no crash)\n", n);
    }
}
