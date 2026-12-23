// ink_log 日志库 —— 示例：Sink 输出目标
// 编译: g++ -std=c++23 -O2 examples/2_sink.cpp -o example_sink -lpthread

#include "log.hpp"
#include <chrono>
#include <filesystem>
#include <string>

int main()
{
    // === ConsoleSink ===

    // 默认：自动检测终端着色，HeaderOnly 风格
    ConsoleSink sink1;

    // 总是着色，整行按级别着色（quill 风格）
    ConsoleSink sink2(ConsoleSink::ColorMode::Always, ConsoleSink::ColorStyle::WholeLine);

    // 永远不着色（管道/重定向场景）
    ConsoleSink sink3(ConsoleSink::ColorMode::Never);

    // ConsoleSink 自动根据日志等级选择输出流：
    // warn 及以下 → stdout，error 及以上 → stderr（编译期决定）

    // === FileSink ===
    const auto temp_dir = std::filesystem::temp_directory_path() /
                          ("ink_log_example2_" +
                           std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    std::error_code ec;
    std::filesystem::create_directories(temp_dir, ec);
    {
        // 追加模式（默认）
        FileSink append_sink((temp_dir / "ink_log_append.log").string().c_str());

        // 截断模式
        FileSink trunc_sink((temp_dir / "ink_log_trunc.log").string().c_str(),
                            FileSink::Mode::Trunc);

        // 也接受 std::filesystem::path
        std::filesystem::path path = temp_dir / "ink_log_path.log";
        FileSink path_sink(path, FileSink::Mode::Append);
    }
    std::filesystem::remove_all(temp_dir, ec);

    return 0;
}
