#include <chrono>
#include <format>
#include <iostream>
#include <sstream>
#include <string>
using namespace std;
using namespace std::chrono;

// 测试迭代次数
constexpr size_t ITERATIONS = 100000;

// 使用 std::format_to_n
void test_format_to()
{
    string buffer;
    auto start = high_resolution_clock::now();

    for (size_t i = 0; i < ITERATIONS; ++i)
    {
        // auto sz = std::formatted_size("Value: {}{}{}{}", "hello", "world!", 3.14, 42);
        auto ret = std::format_to_n(buffer.data(),
                                    buffer.size(),
                                    "Value: {}{}{}{}",
                                    "hello",
                                    "world!",
                                    3.14,
                                    42);

        if (ret.size > buffer.size())
        {
            cout << ret.size << " " << buffer.size() << endl;

            buffer.resize(ret.size);
            cout << buffer.size() << endl;
            std::format_to_n(buffer.data(),
                             buffer.size(),
                             "Value: {}{}{}{}",
                             "hello",
                             "world!",
                             3.14,
                             42);
        }
    }

    auto end = high_resolution_clock::now();
    cout << "std::format_to_n: " << duration_cast<milliseconds>(end - start).count() << " ms"
         << endl;
}

// 使用 std::format
void test_format()
{
    auto start = high_resolution_clock::now();

    for (size_t i = 0; i < ITERATIONS; ++i)
    {
        auto result = std::format("Value: {}{}{}{}", "hello", "world!", 3.14, 42);
        volatile string res2 = result;
    }

    auto end = high_resolution_clock::now();
    cout << "std::format time: " << duration_cast<milliseconds>(end - start).count() << " ms"
         << endl;
}

void test_stringstream()
{
    stringstream ss;
    string str;
    auto start = high_resolution_clock::now();

    for (size_t i = 0; i < ITERATIONS; ++i)
    {
        ss << "hello" << "world!" << 3.14 << 42;
        ss >> str;
    }

    auto end = high_resolution_clock::now();
    cout << "stringstream time: " << duration_cast<milliseconds>(end - start).count() << " ms"
         << endl;
}

int main()
{
    // 测试 std::format_to_n + back_inserter
    test_format_to();

    // 测试 std::format
    test_format();
    test_stringstream();
    return 0;
}

// template <typename FormatString>
// struct SourceLocationWrapper
// {
//     FormatString format_string;
//     std::source_location location;

//     template <typename StringView>
//     requires std::constructible_from<FormatString, StringView>
//     consteval SourceLocationWrapper(StringView&& fmt,
//                                     std::source_location loc =
//                                         std::source_location::current()) noexcept
//         : format_string {std::forward<StringView>(fmt)}, location {loc}
//     {}
// };
