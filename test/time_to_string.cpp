#include <chrono>
#include <iostream>
#include <sstream>
#include <string>
using namespace std;

string using_ostream_localtime_with_cache()
{
    using namespace std::chrono;

    static thread_local decltype(floor<seconds>(system_clock::time_point {})) last_seconds {};
    static thread_local decltype(floor<minutes>(system_clock::time_point {})) last_minutes {};

    static thread_local string time_str(32, '\0');
    static const size_t date_size = sizeof("YYYY-MM-DD") - 1;
    static const size_t time_size = sizeof("HH:MM:") - 1;
    static const size_t seconds_start = date_size + time_size;
    static const size_t milliseconds_size {6};

    auto now = system_clock::now();
    auto current_seconds = floor<seconds>(now);
    auto current_minutes = floor<minutes>(now);

    if (current_seconds != last_seconds)
    {
        if (current_minutes != last_minutes)
        {
            auto tm_time = system_clock::to_time_t(now);
            struct tm local_tm;
            localtime_r(&tm_time, &local_tm);

            std::ostringstream oss;
            oss << (local_tm.tm_year + 1900) << '-' << std::setfill('0') << std::setw(2)
                << (local_tm.tm_mon + 1) << '-' << std::setw(2) << local_tm.tm_mday << ' '
                << std::setw(2) << local_tm.tm_hour << ':' << std::setw(2) << local_tm.tm_min << ':'
                << std::setw(2) << local_tm.tm_sec << '.' << string(milliseconds_size, '0');

            time_str = std::move(oss).str();

            last_minutes = current_minutes;
        }
        else
        {
            int seconds = static_cast<int>(current_seconds.time_since_epoch().count() % 60);
            time_str[seconds_start] = static_cast<char>('0' + (seconds / 10));
            time_str[seconds_start + 1] = static_cast<char>('0' + (seconds % 10));
        }

        last_seconds = current_seconds;
    }

    auto milli = duration_cast<milliseconds>(now - current_seconds).count();

    for (size_t i {1}; i <= milliseconds_size; ++i)
    {
        if (milli == 0) { break; }

        time_str[time_str.size() - i] = static_cast<char>('0' + (milli % 10));

        milli /= 10;
    }

    return time_str;
}

string using_ostream_localtime()
{
    using namespace std::chrono;

    static thread_local seconds last_second {};
    static thread_local string time_str(32, '\0');
    static const size_t milliseconds_size {6};

    auto now = system_clock::now();
    auto micros = duration_cast<microseconds>(now.time_since_epoch());
    auto secs = duration_cast<seconds>(micros);

    if (secs != last_second)
    {
        last_second = secs;

        auto tm_time = system_clock::to_time_t(now);
        struct tm local_tm;
        localtime_r(&tm_time, &local_tm);

        std::ostringstream oss;
        oss << std::setfill('0') << std::setw(4) << (local_tm.tm_year + 1900) << '-' << std::setw(2)
            << (local_tm.tm_mon + 1) << '-' << std::setw(2) << local_tm.tm_mday << ' '
            << std::setw(2) << local_tm.tm_hour << ':' << std::setw(2) << local_tm.tm_min << ':'
            << std::setw(2) << local_tm.tm_sec << '.' << string(milliseconds_size, '0');

        time_str = std::move(oss).str();
    }

    int milliseconds = (micros - secs).count() / 1000;

    for (size_t i {1}; i <= milliseconds_size; ++i)
    {
        if (milliseconds == 0) { break; }

        time_str[time_str.size() - i] = '0' + (milliseconds % 10);

        milliseconds /= 10;
    }

    return time_str;
}

string using_format()
{
    static const auto* zone = chrono::current_zone();

    return format("{:%F %T}", chrono::zoned_time {zone, chrono::system_clock::now()});
}

string using_snprintf_localtime()
{
    using namespace std::chrono;

    static thread_local seconds last_second {};

    static thread_local string time_str(32, '\0'); // 初始化time_str

    auto now = system_clock::now();
    auto micros = duration_cast<microseconds>(now.time_since_epoch());
    auto secs = duration_cast<seconds>(micros);


    if (secs != last_second)
    {
        last_second = secs;

        auto tm_time = system_clock::to_time_t(now);
        struct tm local_tm;
        localtime_r(&tm_time, &local_tm);

        int len = snprintf(data(time_str),
                           size(time_str),
                           "%4d%02d%02d %02d:%02d:%02d",
                           local_tm.tm_year + 1900,
                           local_tm.tm_mon + 1,
                           local_tm.tm_mday,
                           local_tm.tm_hour,
                           local_tm.tm_min,
                           local_tm.tm_sec);
    }


    int milliseconds = (micros - secs).count() / 1000;
    snprintf(data(time_str) + 17, 8, ".%06d", milliseconds);

    return time_str;
}


string using_format_localtime()
{
    using namespace std::chrono;

    static thread_local seconds last_second {};
    static thread_local string time_str(32, '\0');

    auto now = system_clock::now();
    auto micros = duration_cast<microseconds>(now.time_since_epoch());
    auto secs = duration_cast<seconds>(micros);

    if (secs != last_second)
    {
        last_second = secs;

        auto tm_time = system_clock::to_time_t(now);
        struct tm local_tm;
        localtime_r(&tm_time, &local_tm);

        std::format_to(time_str.begin(),
                       "{:04d}{:02d}{:02d} {:02d}:{:02d}:{:02d}",
                       local_tm.tm_year + 1900,
                       local_tm.tm_mon + 1,
                       local_tm.tm_mday,
                       local_tm.tm_hour,
                       local_tm.tm_min,
                       local_tm.tm_sec);
    }

    int milliseconds = (micros - secs).count() / 1000;
    std::format_to(time_str.begin() + 17, ".{:06d}", milliseconds);

    return time_str;
}

string using_strftime_localtime()
{
    using namespace std::chrono;

    static thread_local seconds last_second {};
    static thread_local string time_str(32, '\0');

    auto now = system_clock::now();
    auto micros = duration_cast<microseconds>(now.time_since_epoch());
    auto secs = duration_cast<seconds>(micros);

    if (secs != last_second)
    {
        last_second = secs;

        auto tm_time = system_clock::to_time_t(now);
        struct tm local_tm;
        localtime_r(&tm_time, &local_tm);

        strftime(&time_str[0], time_str.size(), "%Y-%m-%d %H:%M:%S", &local_tm);
    }

    int milliseconds = (micros - secs).count() / 1000;
    snprintf(data(time_str) + 17, 8, ".%06d", milliseconds);

    return time_str;
}


int main()
{
    string str;

    auto start = chrono::system_clock::now();
    for (size_t i {}; i < 1000000; ++i) { str = using_snprintf_localtime(); }
    cout << "using_snprintf_localtime" << '\n';
    auto end = chrono::system_clock::now();
    cout << str << '\n';
    cout << chrono::duration_cast<chrono::milliseconds>(end - start).count() << '\n';

    start = chrono::system_clock::now();
    for (size_t i {}; i < 1000000; ++i) { str = using_ostream_localtime(); }
    end = chrono::system_clock::now();
    cout << "using_ostream_localtime" << '\n';
    cout << str << '\n';
    cout << chrono::duration_cast<chrono::milliseconds>(end - start).count() << '\n';

    start = chrono::system_clock::now();
    for (size_t i {}; i < 1000000; ++i) { str = using_ostream_localtime_with_cache(); }
    end = chrono::system_clock::now();
    cout << "using_ostream_localtime_with_cache" << '\n';
    cout << str << '\n';
    cout << chrono::duration_cast<chrono::milliseconds>(end - start).count() << '\n';

    start = chrono::system_clock::now();
    for (size_t i {}; i < 1000000; ++i) { str = using_format_localtime(); }
    end = chrono::system_clock::now();
    cout << "using_format_localtime" << '\n';
    cout << str << '\n';
    cout << chrono::duration_cast<chrono::milliseconds>(end - start).count() << '\n';

    start = chrono::system_clock::now();
    for (size_t i {}; i < 1000000; ++i) { str = using_strftime_localtime(); }
    end = chrono::system_clock::now();
    cout << "using_strftime_localtime" << '\n';
    cout << str << '\n';
    cout << chrono::duration_cast<chrono::milliseconds>(end - start).count() << '\n';

    start = chrono::system_clock::now();
    for (size_t i {}; i < 1000000; ++i) { str = using_format(); }
    end = chrono::system_clock::now();
    cout << "using_format" << '\n';
    cout << str << '\n';
    cout << chrono::duration_cast<chrono::milliseconds>(end - start).count() << '\n';
}

// using_snprintf_localtime
// 20250319 15:25:29.000741
// 64
// using_ostream_localtime
// 2025-03-19 15:25:29.000785
// 44
// using_ostream_localtime_with_cache
// 2025-03-19 15:25:29.000829
// 43
// using_format_localtime
// 20250319 15:25:29.000916
// 86
// using_strftime_localtime
// 2025-03-19 15:25:.000975
// 59
// using_format
// 2025-03-19 15:25:30.310303971
// 334
