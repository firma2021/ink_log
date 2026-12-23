#include "mpsc_queue.hpp" // 假设 mpsc_queue 的实现文件
#include <chrono>
#include <condition_variable>
#include <iostream>
#include <limits>
#include <mutex>
#include <optional>
#include <queue>
#include <thread>
#include <vector>

// 使用锁和条件变量实现的简单队列
template <typename T>
class locked_queue
{
private:
    std::queue<T> queue_;
    std::mutex mutex_;
    std::condition_variable cond_var_;

public:
    void push(const T& value)
    {
        std::lock_guard<std::mutex> lock(mutex_);
        queue_.push(value);
        cond_var_.notify_one();
    }

    std::optional<T> pop()
    {
        std::unique_lock<std::mutex> lock(mutex_);
        cond_var_.wait(lock, [this] { return !queue_.empty(); });
        T value = queue_.front();
        queue_.pop();
        return value;
    }
};

void test_mpsc_queue_correctness()
{
    constexpr size_t num_producers = 10;
    constexpr size_t num_items_per_producer = 10000;

    mpsc_queue<size_t> queue(4096); // 使用 mpsc_queue
    std::atomic<size_t> total_items_produced = 0;
    std::atomic<size_t> total_items_consumed = 0;
    std::atomic<size_t> sum_expected = 0;
    size_t sum_res = 0;

    // 启动生产者线程
    std::vector<std::thread> producers;
    for (size_t i = 0; i < num_producers; ++i)
    {
        producers.emplace_back(
            [&, i]()
            {
                for (size_t j = 0; j < num_items_per_producer; ++j)
                {
                    size_t value = (i * num_items_per_producer) + j;
                    sum_expected += value;
                    size_t pos = queue.get_write_pos();
                    queue[pos] = value;
                    queue.confirm_write(pos);
                    total_items_produced.fetch_add(1, std::memory_order_relaxed);
                }
            });
    }

    // 启动消费者线程
    std::thread consumer(
        [&]()
        {
            while (true)
            {
                auto pos = queue.try_read();
                if (pos)
                {
                    size_t value = queue[*pos];
                    if (value == std::numeric_limits<size_t>::max()) { break; }
                    queue.read_done();
                    sum_res += value;
                    total_items_consumed.fetch_add(1, std::memory_order_relaxed);
                }
                else { std::this_thread::yield(); }
            }
        });

    for (auto& producer : producers) { producer.join(); }
    size_t pos = queue.get_write_pos();
    queue[pos] = std::numeric_limits<size_t>::max();
    queue.confirm_write(pos);
    consumer.join();

    // 验证结果
    std::cout << "Total items produced: " << total_items_produced.load() << std::endl;
    std::cout << "Total items consumed: " << total_items_consumed.load() << std::endl;
    std::cout << "Sum expected: " << sum_expected << std::endl;
    std::cout << "Sum result: " << sum_res << std::endl;

    if (total_items_produced == total_items_consumed && sum_expected == sum_res)
    {
        std::cout << "MPSC queue correctness test passed!" << std::endl;
    }
    else { std::cout << "MPSC queue correctness test failed!" << std::endl; }
}

void test_queue_performance()
{
    constexpr size_t num_producers = 16;
    constexpr size_t num_items_per_producer = 100000;

    mpsc_queue<int> mpsc_queue(1024 * 1024); // 使用 mpsc_queue
    locked_queue<int> locked_queue;          // 使用锁和条件变量的队列

    auto test_mpsc = [&]()
    {
        std::vector<std::thread> producers;
        std::thread consumer;

        auto start_time = std::chrono::high_resolution_clock::now();

        // 启动生产者线程
        for (size_t i = 0; i < num_producers; ++i)
        {
            producers.emplace_back(
                [&, i]()
                {
                    for (size_t j = 0; j < num_items_per_producer; ++j)
                    {
                        size_t pos = mpsc_queue.get_write_pos();
                        mpsc_queue[pos] = i * num_items_per_producer + j;
                        mpsc_queue.confirm_write(pos);
                    }
                });
        }

        // 启动消费者线程
        consumer = std::thread(
            [&]()
            {
                size_t consumed_count = 0;
                while (consumed_count < num_producers * num_items_per_producer)
                {
                    auto pos = mpsc_queue.try_read();
                    if (pos)
                    {
                        int value = mpsc_queue[*pos];
                        mpsc_queue.read_done();
                        ++consumed_count;
                    }
                    else { std::this_thread::yield(); }
                }
            });

        // 等待所有线程完成
        for (auto& producer : producers) { producer.join(); }
        consumer.join();

        auto end_time = std::chrono::high_resolution_clock::now();
        return std::chrono::duration_cast<std::chrono::milliseconds>(end_time - start_time).count();
    };

    auto test_locked = [&]()
    {
        std::vector<std::thread> producers;
        std::thread consumer;

        auto start_time = std::chrono::high_resolution_clock::now();

        // 启动生产者线程
        for (size_t i = 0; i < num_producers; ++i)
        {
            producers.emplace_back(
                [&, i]()
                {
                    for (size_t j = 0; j < num_items_per_producer; ++j)
                    {
                        locked_queue.push(i * num_items_per_producer + j);
                    }
                });
        }

        // 启动消费者线程
        consumer = std::thread(
            [&]()
            {
                size_t consumed_count = 0;
                while (consumed_count < num_producers * num_items_per_producer)
                {
                    auto value = locked_queue.pop();
                    if (value) { ++consumed_count; }
                    else { std::this_thread::yield(); }
                }
            });

        // 等待所有线程完成
        for (auto& producer : producers) { producer.join(); }
        consumer.join();

        auto end_time = std::chrono::high_resolution_clock::now();
        return std::chrono::duration_cast<std::chrono::milliseconds>(end_time - start_time).count();
    };

    // 测试 MPSC 队列性能
    auto mpsc_time = test_mpsc();
    std::cout << "MPSC queue time: " << mpsc_time << " ms" << std::endl;

    // 测试锁队列性能
    auto locked_time = test_locked();
    std::cout << "Locked queue time: " << locked_time << " ms" << std::endl;
}

int main()
{
    std::cout << "Testing MPSC queue correctness..." << std::endl;
    test_mpsc_queue_correctness();

    std::cout << "\nTesting queue performance..." << std::endl;
    test_queue_performance();

    return 0;
}
