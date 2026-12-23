#pragma once

#include <atomic>
#include <csignal>
#include <cstring>
#ifdef __linux__
    #include <unistd.h>
#endif
// ==========================================
// 信号处理器：崩溃时 flush 异步日志（来自 Quill/Reckless）
// 设计要点:
//   - 原子锁确保只进入一次
//   - SA_RESETHAND 一次性信号处理器，防止递归崩溃（来自 Reckless）
//   - sigfillset 阻塞所有信号，确保 flush 不被中断（来自 Reckless）
//   - alarm 超时保底：信号处理器卡住时强制终止（来自 Quill）
//   - 不覆盖用户已注册的自定义信号处理器（来自 Reckless）
// ==========================================

class SignalHandler
{
public:
    struct Config
    {
        // 信号处理器超时（秒），超时后 alarm 会重新 raise 原始信号强制终止
        // 防止 flush 死锁导致僵尸进程（来自 Quill）
        unsigned timeout_seconds = 20;
    };

    using FlushFunction = void (*)();

    static void install(FlushFunction flush_fn) { install(flush_fn, Config {}); }

    static void install(FlushFunction flush_fn, Config config)
    {
        auto& self = instance();
        if (self.installed.exchange(true, std::memory_order_acq_rel)) { return; }
        self.flush_fn = flush_fn;
        self.config = config;

#ifdef __linux__
        // 要捕获的致命信号
        constexpr int signals[] = {SIGSEGV, SIGABRT, SIGFPE, SIGBUS, SIGILL, SIGTERM};
        for (int sig : signals)
        {
            struct sigaction old_act;
            struct sigaction new_act;
            std::memset(&new_act, 0, sizeof(new_act));
            new_act.sa_handler = &on_signal;
            sigfillset(&new_act.sa_mask);    // 阻塞所有信号（来自 Reckless）
            new_act.sa_flags = SA_RESETHAND; // 一次性，防止递归崩溃（来自 Reckless）

            // 只覆盖 SIG_DFL，不覆盖用户自定义处理器（来自 Reckless）
            if (::sigaction(sig, nullptr, &old_act) == 0 && old_act.sa_handler == SIG_DFL)
            {
                ::sigaction(sig, &new_act, nullptr);
            }
        }
#else
        // 非Linux平台：std::signal（简化版，无SA_RESETHAND）
        constexpr int signals[] = {SIGSEGV, SIGABRT, SIGFPE, SIGILL, SIGTERM};
        for (int sig : signals)
        {
            auto* old = std::signal(sig, &on_signal_std);
            if (old != SIG_DFL && old != SIG_ERR) { std::signal(sig, old); }
        }
#endif
    }

    static void uninstall()
    {
        auto& self = instance();
        if (!self.installed.exchange(false, std::memory_order_acq_rel)) { return; }

#ifdef __linux__
        // 恢复默认处理器
        constexpr int signals[] = {SIGSEGV, SIGABRT, SIGFPE, SIGBUS, SIGILL, SIGTERM};
        for (int sig : signals)
        {
            struct sigaction act;
            std::memset(&act, 0, sizeof(act));
            act.sa_handler = SIG_DFL;
            ::sigaction(sig, &act, nullptr);
        }
#endif
    }

private:
    static SignalHandler& instance()
    {
        static SignalHandler self;
        return self;
    }

#ifdef __linux__
    static void on_signal(int sig)
    {
        auto& self = instance();
        // 原子锁：仅第一个线程进入（来自 Quill）
        if (self.signal_lock.fetch_add(1) != 0)
        {
            while (true) { ::pause(); }
        }

        // alarm 超时保底（来自 Quill）
        if (self.config.timeout_seconds > 0)
        {
            struct sigaction act;
            std::memset(&act, 0, sizeof(act));
            act.sa_handler = &on_alarm;
            ::sigaction(SIGALRM, &act, nullptr);
            ::alarm(self.config.timeout_seconds);
        }

        // flush 异步日志
        if (self.flush_fn) { self.flush_fn(); }

        // 恢复默认并重新 raise（SA_RESETHAND 已自动恢复，但保险起见）
        std::signal(sig, SIG_DFL);
        ::raise(sig);
    }

    static void on_alarm(int)
    {
        // alarm 超时：强制终止，防止僵尸进程（来自 Quill）
        ::_exit(128 + SIGALRM);
    }
#else
    static void on_signal_std(int sig)
    {
        auto& self = instance();
        if (self.flush_fn) { self.flush_fn(); }
        std::signal(sig, SIG_DFL);
        ::raise(sig);
    }
#endif

    FlushFunction flush_fn = nullptr;
    Config config;
    std::atomic<bool> installed {false};
    std::atomic<unsigned> signal_lock {0};
};
