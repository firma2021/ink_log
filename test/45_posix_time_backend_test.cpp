#include "../log.hpp"
#include "test_temp_path.hpp"

#include <catch2/catch_test_macros.hpp>
#include <chrono>
#include <cstddef>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <string>
#include <string_view>
#include <utility>

#if defined(INK_LOG_TIME_BACKEND_POSIX) && INK_LOG_TIME_BACKEND_POSIX
    #include <cerrno>
    #include <cstdlib>
    #include <sys/types.h>
    #include <sys/wait.h>
    #include <unistd.h>

namespace
{

using SystemClock = std::chrono::system_clock;

SystemClock::time_point utc_tp(int year,
                               int month,
                               int day,
                               int hour,
                               int minute,
                               int second,
                               int millisecond = 0)
{
    using namespace std::chrono;
    const auto ymd = std::chrono::year {year} /
                     std::chrono::month {static_cast<unsigned>(month)} /
                     std::chrono::day {static_cast<unsigned>(day)};
    const auto duration = sys_days {ymd}.time_since_epoch() + hours {hour} +
                          minutes {minute} + seconds {second} + milliseconds {millisecond};
    return SystemClock::time_point {duration_cast<SystemClock::duration>(duration)};
}

std::string format_tp(SystemClock::time_point tp)
{
    char buf[24] {};
    auto* const end = TimeFormatter::format_to(buf, tp);
    return std::string {buf, static_cast<std::size_t>(end - buf)};
}

std::string probe_local_day(SystemClock::time_point tp)
{
    std::chrono::local_days day {};
    if (!ink_log_time_detail::local_date_from_time_point(tp, day)) { return "ERR"; }
    return std::to_string(static_cast<long long>(day.time_since_epoch().count()));
}

std::string expected_local_day(int year, int month, int day)
{
    using namespace std::chrono;
    const auto ymd = std::chrono::year {year} /
                     std::chrono::month {static_cast<unsigned>(month)} /
                     std::chrono::day {static_cast<unsigned>(day)};
    return std::to_string(static_cast<long long>(sys_days {ymd}.time_since_epoch().count()));
}

FormattedMsg make_msg(std::string_view text)
{
    FormattedMsg msg {};
    msg.level = LogLevel::info;
    const std::string_view header = "INFO: ";
    msg.header_len = static_cast<int>(header.size());
    std::memcpy(msg.buf, header.data(), header.size());
    std::memcpy(msg.buf + header.size(), text.data(), text.size());
    msg.buf[header.size() + text.size()] = '\n';
    msg.total_len = static_cast<int>(header.size() + text.size() + 1);
    return msg;
}

std::string read_file(const std::filesystem::path& path)
{
    std::ifstream in(path, std::ios::binary);
    return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

std::size_t count_lines_containing(const std::filesystem::path& dir,
                                   std::string_view prefix,
                                   std::string_view needle)
{
    std::size_t count = 0;
    std::error_code ec;
    for (const auto& entry : std::filesystem::directory_iterator(dir, ec))
    {
        if (!entry.is_regular_file(ec)) { continue; }
        if (!entry.path().filename().string().starts_with(std::string {prefix})) { continue; }
        std::ifstream in(entry.path());
        std::string line;
        while (std::getline(in, line))
        {
            if (line.find(needle) != std::string::npos) { ++count; }
        }
    }
    return count;
}

// Each timezone scenario runs in a separate forked process: setenv("TZ")/tzset
// are process-global and must not race with concurrent tests or other zones.
std::string run_in_tz_child(const char* tz, const std::function<std::string()>& scenario)
{
    int fds[2] {};
    REQUIRE(::pipe(fds) == 0);
    const pid_t pid = ::fork();
    REQUIRE(pid >= 0);
    if (pid == 0)
    {
        ::close(fds[0]);
        if (::setenv("TZ", tz, 1) != 0) { ::_exit(90); }
        ::tzset();
        std::string output;
        try
        {
            output = scenario();
        }
        catch (...)
        {
            ::_exit(91);
        }
        const char* cursor = output.data();
        std::size_t remaining = output.size();
        while (remaining > 0)
        {
            const auto written = ::write(fds[1], cursor, remaining);
            if (written <= 0)
            {
                if (written < 0 && errno == EINTR) { continue; }
                ::_exit(92);
            }
            cursor += written;
            remaining -= static_cast<std::size_t>(written);
        }
        ::close(fds[1]);
        ::_exit(0);
    }

    ::close(fds[1]);
    std::string output;
    char chunk[512];
    for (;;)
    {
        const auto got = ::read(fds[0], chunk, sizeof(chunk));
        if (got > 0)
        {
            output.append(chunk, static_cast<std::size_t>(got));
            continue;
        }
        if (got < 0 && errno == EINTR) { continue; }
        break;
    }
    ::close(fds[0]);
    int status = 0;
    REQUIRE(::waitpid(pid, &status, 0) == pid);
    REQUIRE(WIFEXITED(status));
    REQUIRE(WEXITSTATUS(status) == 0);
    return output;
}

std::string utc_zone_scenario()
{
    std::string out;
    const auto append = [&](SystemClock::time_point tp)
    {
        out += format_tp(tp);
        out += '\n';
    };
    append(utc_tp(2024, 1, 15, 12, 34, 56, 123));
    append(utc_tp(2024, 1, 15, 12, 34, 56, 789));
    append(utc_tp(2024, 1, 15, 12, 34, 57, 0));
    append(utc_tp(2024, 1, 15, 12, 34, 56, 500)); // time moves backwards
    append(utc_tp(2024, 1, 15, 23, 59, 59, 999)); // local midnight boundary
    append(utc_tp(2024, 1, 16, 0, 0, 0, 0));
    append(SystemClock::time_point {std::chrono::milliseconds {-1}});
    append(SystemClock::time_point {std::chrono::milliseconds {-1000}});
    append(SystemClock::time_point {std::chrono::milliseconds {-1001}});
    out += probe_local_day(utc_tp(2024, 1, 15, 23, 59, 59, 999));
    out += '|';
    out += probe_local_day(utc_tp(2024, 1, 16, 0, 0, 0, 0));
    out += '|';
    out += probe_local_day(SystemClock::time_point {std::chrono::milliseconds {-1}});
    out += '\n';
    return out;
}

std::string offset_zone_scenario()
{
    std::string out;
    const auto append = [&](SystemClock::time_point tp)
    {
        out += format_tp(tp);
        out += '\n';
    };
    append(utc_tp(2024, 1, 15, 6, 30, 0, 0));
    append(utc_tp(2024, 1, 15, 18, 29, 59, 999));
    append(utc_tp(2024, 1, 15, 18, 30, 0, 0));
    out += probe_local_day(utc_tp(2024, 1, 15, 18, 29, 59, 999));
    out += '|';
    out += probe_local_day(utc_tp(2024, 1, 15, 18, 30, 0, 0));
    out += '\n';
    return out;
}

std::string dst_zone_scenario()
{
    std::string out;
    const auto append = [&](SystemClock::time_point tp)
    {
        out += format_tp(tp);
        out += '\n';
    };
    append(utc_tp(2024, 3, 10, 6, 59, 59, 999));
    append(utc_tp(2024, 3, 10, 7, 0, 0, 0));
    append(utc_tp(2024, 11, 3, 5, 59, 59, 999));
    append(utc_tp(2024, 11, 3, 6, 0, 0, 0));
    return out;
}

std::string conversion_failure_scenario()
{
    std::string out;
    const auto valid_tp = utc_tp(2024, 1, 15, 12, 0, 0, 0);
    ink_log_time_test_hook::fail_next_conversion_once();
    out += format_tp(valid_tp);
    out += '|';
    out += format_tp(utc_tp(2024, 1, 15, 12, 0, 1, 0));
    out += '|';

    std::chrono::local_days day {};
    ink_log_time_test_hook::fail_next_conversion_once();
    const bool failed = !ink_log_time_detail::local_date_from_time_point(valid_tp, day);
    const bool recovered = ink_log_time_detail::local_date_from_time_point(valid_tp, day);
    out += failed ? "failed" : "unexpected";
    out += '|';
    out += recovered ? "recovered" : "unexpected";
    out += '|';
    out += utc_tp(2024, 1, 15, 12, 0, 0, 0) == valid_tp ? "same" : "diff";
    return out;
}

} // namespace

TEST_CASE("Step16B POSIX localtime_r formatter covers UTC, milliseconds, midnight, negatives and failure",
          "[time_backend][posix][step16b]")
{
    static_assert(INK_LOG_TIME_BACKEND_POSIX == 1);
    REQUIRE(std::string_view {ink_log_time_detail::backend_name()} == "posix-localtime_r");
    REQUIRE(std::string_view {ink_log_time_detail::kInvalidFormattedTime, 23} ==
            "INVALID-TIME-VALUE-0000");
    REQUIRE(std::string {ink_log_time_detail::kInvalidFormattedTime, 23}.size() == 23);

    const std::string expected_utc =
        "2024-01-15 12:34:56.123\n"
        "2024-01-15 12:34:56.789\n"
        "2024-01-15 12:34:57.000\n"
        "2024-01-15 12:34:56.500\n"
        "2024-01-15 23:59:59.999\n"
        "2024-01-16 00:00:00.000\n"
        "1969-12-31 23:59:59.999\n"
        "1969-12-31 23:59:59.000\n"
        "1969-12-31 23:59:58.999\n" +
        expected_local_day(2024, 1, 15) + "|" + expected_local_day(2024, 1, 16) + "|" +
        expected_local_day(1969, 12, 31) + "\n";
    REQUIRE(run_in_tz_child("UTC0", &utc_zone_scenario) == expected_utc);

    const std::string expected_failure =
        "INVALID-TIME-VALUE-0000|2024-01-15 12:00:01.000|failed|recovered|same";
    REQUIRE(run_in_tz_child("UTC0", &conversion_failure_scenario) == expected_failure);
}

TEST_CASE("Step16B POSIX localtime_r formatter handles non-hour offsets and DST transitions",
          "[time_backend][posix][dst][step16b]")
{
    const std::string expected_offset =
        "2024-01-15 12:00:00.000\n"
        "2024-01-15 23:59:59.999\n"
        "2024-01-16 00:00:00.000\n" +
        expected_local_day(2024, 1, 15) + "|" + expected_local_day(2024, 1, 16) + "\n";
    REQUIRE(run_in_tz_child("IST-5:30", &offset_zone_scenario) == expected_offset);

    // POSIX TZ: EST5EDT with US transition rules.
    const std::string expected_dst =
        "2024-03-10 01:59:59.999\n"
        "2024-03-10 03:00:00.000\n"
        "2024-11-03 01:59:59.999\n"
        "2024-11-03 01:00:00.000\n";
    REQUIRE(run_in_tz_child("EST5EDT,M3.2.0/2,M11.1.0/2", &dst_zone_scenario) ==
            expected_dst);
}

TEST_CASE("Step16B RotatingFileSink uses per-write local date and rotates forward and backward",
          "[time_backend][posix][rotating][step16b]")
{
    const auto dir = ink_log_test::unique_temp_dir("posix_rot_date");
    const auto base = dir / "app.log";
    const std::string base_str = base.string();
    const auto scenario = [base_str]() -> std::string
    {
        ink_log_rotating_test_hook::clear();
        ink_log_rotating_test_hook::clear_now_override();
        RotatingFileSink::Config cfg;
        cfg.max_file_size = 0;
        cfg.max_backup_files = 3;
        cfg.flush_interval = std::chrono::milliseconds(0);
        // Local Jan 15 23:59:59.5 (UTC+05:30) despite UTC still Jan 15.
        ink_log_rotating_test_hook::set_now_override(
            utc_tp(2024, 1, 15, 18, 29, 59, 500));
        RotatingFileSink sink {base_str.c_str(), cfg};
        const auto first = make_msg("first");
        const auto second = make_msg("second");
        const auto third = make_msg("third");
        sink.write(first, nullptr);
        if (read_file(sink.current_file_path()) != "INFO: first\n") { return "FIRST_BAD"; }
        // Local Jan 16 00:00:00 (UTC still Jan 15): local date forward rotation.
        ink_log_rotating_test_hook::set_now_override(utc_tp(2024, 1, 15, 18, 30, 0, 0));
        sink.write(second, nullptr);
        if (read_file(sink.current_file_path()) != "INFO: second\n") { return "SECOND_BAD"; }
        // Local Jan 15 23:30 (backwards date): local date backward rotation.
        ink_log_rotating_test_hook::set_now_override(utc_tp(2024, 1, 15, 18, 0, 0, 0));
        sink.write(third, nullptr);
        if (read_file(sink.current_file_path()) != "INFO: third\n") { return "THIRD_BAD"; }
        const auto result = sink.current_file_path().filename().string() + "|" +
                            read_file(sink.current_file_path());
        ink_log_rotating_test_hook::clear_now_override();
        return result;
    };
    const std::string output = run_in_tz_child("IST-5:30", scenario);
    REQUIRE(output == "app-1.log|INFO: third\n");
    REQUIRE(count_lines_containing(dir, "app", "INFO: first") == 1);
    REQUIRE(count_lines_containing(dir, "app", "INFO: second") == 1);
    REQUIRE(count_lines_containing(dir, "app", "INFO: third") == 1);
}

TEST_CASE("Step16B RotatingFileSink reports local conversion failure and keeps file usable",
          "[time_backend][posix][rotating][failure][step16b]")
{
    const auto dir = ink_log_test::unique_temp_dir("posix_rot_failure");
    const auto base = dir / "app.log";
    const auto init_base = dir / "init.log";
    const std::string base_str = base.string();
    const std::string init_base_str = init_base.string();
    const auto scenario = [base_str, init_base_str]() -> std::string
    {
        ink_log_rotating_test_hook::clear();
        ink_log_rotating_test_hook::clear_now_override();
        ink_log_time_test_hook::clear_conversion_failures();
        RotatingFileSink::Config cfg;
        cfg.max_file_size = 0;
        cfg.max_backup_files = 3;
        cfg.flush_interval = std::chrono::milliseconds(0);
        ink_log_rotating_test_hook::set_now_override(utc_tp(2024, 1, 15, 12, 0, 0, 0));

        // init() must explicitly throw before opening any file.
        ink_log_time_test_hook::fail_next_conversion_once();
        bool init_threw = false;
        try
        {
            RotatingFileSink failed_init {init_base_str.c_str(), cfg};
            (void)failed_init;
        }
        catch (const LogError&)
        {
            init_threw = true;
        }
        if (!init_threw) { return "INIT_NOT_THROWN"; }
        if (std::filesystem::exists(init_base_str)) { return "INIT_FILE_CREATED"; }

        RotatingFileSink sink {base_str.c_str(), cfg};
        const auto first = make_msg("first");
        const auto second = make_msg("second");
        const auto short_msg = make_msg("x");
        sink.write(first, nullptr);
        if (read_file(sink.current_file_path()) != "INFO: first\n") { return "FIRST_BAD"; }

        // write_impl conversion failure: explicit LogError, existing file untouched.
        ink_log_time_test_hook::fail_next_conversion_once();
        bool write_threw = false;
        try
        {
            sink.write(second, nullptr);
        }
        catch (const LogError&)
        {
            write_threw = true;
        }
        if (!write_threw) { return "WRITE_NOT_THROWN"; }
        if (read_file(sink.current_file_path()) != "INFO: first\n") { return "FILE_CHANGED"; }
        sink.flush(nullptr);
        sink.sync(nullptr);

        // Without failure the same sink continues writing to the existing file.
        sink.write(short_msg, nullptr);
        if (read_file(sink.current_file_path()) != "INFO: first\nINFO: x\n")
        {
            return "RECOVERY_BAD";
        }
        sink.flush(nullptr);
        sink.sync(nullptr);
        ink_log_time_test_hook::clear_conversion_failures();
        ink_log_rotating_test_hook::clear_now_override();
        return "OK";
    };
    REQUIRE(run_in_tz_child("UTC0", scenario) == "OK");
    REQUIRE(count_lines_containing(dir, "app", "INFO: first") == 1);
    REQUIRE(count_lines_containing(dir, "app", "INFO: second") == 0);
    REQUIRE(count_lines_containing(dir, "app", "INFO: x") == 1);
}

#else

TEST_CASE("Step16B POSIX localtime_r backend tests skipped on non-POSIX platform",
          "[time_backend][posix][step16b]")
{
    SUCCEED("POSIX localtime_r backend is not selected on this platform");
}

#endif
