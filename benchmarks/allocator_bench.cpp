#include "memory_allocator/allocator.hpp"

#include <algorithm>
#include <barrier>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdlib>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <numeric>
#include <random>
#include <string>
#include <thread>
#include <vector>

using Clock = std::chrono::steady_clock;

struct Item {
    void* pointer = nullptr;
};

struct Operation {
    bool allocation = false;
    std::size_t size = 0;
    std::size_t live_index = 0;
};

struct Workload {
    std::string name;
    std::size_t live_limit;
    std::vector<std::size_t> sizes;
};

struct TrialResult {
    double seconds = 0.0;
    std::size_t operations = 0;
    std::vector<double> sampled_latency_ns;
};

struct Summary {
    double median_ops_per_second = 0.0;
    double mean_ops_per_second = 0.0;
    double stddev_ops_per_second = 0.0;
    double p50_latency_ns = 0.0;
    double p95_latency_ns = 0.0;
    double p99_latency_ns = 0.0;
};

std::vector<Operation> make_trace(const Workload& workload,
                                  std::size_t operation_count,
                                  std::uint64_t seed) {
    std::mt19937_64 rng(seed);
    std::vector<Operation> trace;
    trace.reserve(operation_count + workload.live_limit);
    std::vector<std::size_t> live_sizes;
    live_sizes.reserve(workload.live_limit);

    for (std::size_t i = 0; i < operation_count; ++i) {
        const bool should_allocate = live_sizes.size() < workload.live_limit &&
            (live_sizes.empty() || (rng() % 100U) < 55U);
        if (should_allocate) {
            const std::size_t size = workload.sizes[
                static_cast<std::size_t>(rng() % workload.sizes.size())];
            trace.push_back({true, size, 0});
            live_sizes.push_back(size);
        } else {
            const std::size_t index = static_cast<std::size_t>(rng() % live_sizes.size());
            trace.push_back({false, 0, index});
            live_sizes[index] = live_sizes.back();
            live_sizes.pop_back();
        }
    }

    // Drain the live set so every allocation is paired with a deallocation.
    while (!live_sizes.empty()) {
        trace.push_back({false, 0, live_sizes.size() - 1});
        live_sizes.pop_back();
    }
    return trace;
}

template <typename Allocate, typename Deallocate>
TrialResult run_trial(const std::vector<std::vector<Operation>>& traces,
                      Allocate allocate, Deallocate deallocate) {
    const std::size_t thread_count = traces.size();
    std::barrier sync(static_cast<std::ptrdiff_t>(thread_count + 1));
    std::vector<std::vector<double>> worker_latencies(thread_count);
    std::vector<std::thread> workers;
    workers.reserve(thread_count);
    std::size_t total_operations = 0;

    for (std::size_t t = 0; t < thread_count; ++t) {
        total_operations += traces[t].size();
        worker_latencies[t].reserve(traces[t].size() / 128 + 1);
        workers.emplace_back([&, t] {
            std::vector<Item> live;
            live.reserve(512);
            const auto& trace = traces[t];
            sync.arrive_and_wait(); // Worker is ready; main thread releases the timed run.

            for (std::size_t i = 0; i < trace.size(); ++i) {
                const Operation& operation = trace[i];
                const bool sample = (i % 128U) == 0U;
                const auto before = sample ? Clock::now() : Clock::time_point{};

                if (operation.allocation) {
                    void* pointer = allocate(operation.size);
                    live.push_back({pointer});
                } else {
                    const std::size_t index = operation.live_index;
                    deallocate(live[index].pointer);
                    live[index] = live.back();
                    live.pop_back();
                }

                if (sample) {
                    const auto after = Clock::now();
                    worker_latencies[t].push_back(
                        std::chrono::duration<double, std::nano>(after - before).count());
                }
            }
            sync.arrive_and_wait(); // All timed operations are complete.
        });
    }

    const auto start = Clock::now();
    sync.arrive_and_wait();
    sync.arrive_and_wait();
    const auto finish = Clock::now();
    for (auto& worker : workers) {
        worker.join(); // Thread-cache destruction is deliberately outside timed region.
    }

    TrialResult result;
    result.seconds = std::chrono::duration<double>(finish - start).count();
    result.operations = total_operations;
    for (auto& samples : worker_latencies) {
        result.sampled_latency_ns.insert(result.sampled_latency_ns.end(),
                                         samples.begin(), samples.end());
    }
    return result;
}

double percentile(std::vector<double> values, double fraction) {
    if (values.empty()) return 0.0;
    std::sort(values.begin(), values.end());
    const double position = fraction * static_cast<double>(values.size() - 1);
    const auto lower = static_cast<std::size_t>(std::floor(position));
    const auto upper = static_cast<std::size_t>(std::ceil(position));
    const double weight = position - static_cast<double>(lower);
    return values[lower] * (1.0 - weight) + values[upper] * weight;
}

Summary summarize(const std::vector<TrialResult>& trials) {
    std::vector<double> rates;
    std::vector<double> latencies;
    rates.reserve(trials.size());
    for (const auto& trial : trials) {
        rates.push_back(static_cast<double>(trial.operations) / trial.seconds);
        latencies.insert(latencies.end(), trial.sampled_latency_ns.begin(),
                         trial.sampled_latency_ns.end());
    }

    Summary result;
    std::sort(rates.begin(), rates.end());
    result.median_ops_per_second = percentile(rates, 0.50);
    result.mean_ops_per_second = std::accumulate(rates.begin(), rates.end(), 0.0) /
                                 static_cast<double>(rates.size());
    double squared_sum = 0.0;
    for (double rate : rates) {
        const double difference = rate - result.mean_ops_per_second;
        squared_sum += difference * difference;
    }
    if (rates.size() > 1) {
        result.stddev_ops_per_second = std::sqrt(
            squared_sum / static_cast<double>(rates.size() - 1));
    }
    result.p50_latency_ns = percentile(latencies, 0.50);
    result.p95_latency_ns = percentile(latencies, 0.95);
    result.p99_latency_ns = percentile(latencies, 0.99);
    return result;
}

void write_row(std::ofstream& csv, const std::string& workload,
               const std::string& allocator, std::size_t threads,
               std::size_t trial_count, const std::vector<TrialResult>& trials) {
    const Summary summary = summarize(trials);
    const std::size_t operations = trials.front().operations;
    csv << workload << ',' << allocator << ',' << threads << ',' << trial_count << ','
        << operations << ',' << std::setprecision(12) << summary.median_ops_per_second << ','
        << summary.mean_ops_per_second << ',' << summary.stddev_ops_per_second << ','
        << summary.p50_latency_ns << ',' << summary.p95_latency_ns << ','
        << summary.p99_latency_ns << '\n';

    std::cout << std::left << std::setw(14) << workload << std::setw(14) << allocator
              << " threads=" << std::setw(2) << threads
              << " median=" << std::fixed << std::setprecision(2)
              << summary.median_ops_per_second / 1.0e6 << " Mops/s"
              << " p99_sample=" << summary.p99_latency_ns << " ns\n";
}

int main(int argc, char** argv) {
    const std::string output = argc > 1 ? argv[1] : "results/benchmark_v2.csv";
    const std::size_t operations_per_thread = argc > 2
        ? static_cast<std::size_t>(std::stoull(argv[2])) : 100000;
    const std::size_t trial_count = argc > 3
        ? static_cast<std::size_t>(std::stoull(argv[3])) : 10;
    if (operations_per_thread == 0 || trial_count < 2) {
        std::cerr << "Usage: memory_allocator_bench [csv_path] [operations_per_thread>0] [trials>=2]\n";
        return 2;
    }

    std::ofstream csv(output);
    if (!csv) {
        std::cerr << "Unable to open output file: " << output << '\n';
        return 1;
    }
    csv << "workload,allocator,threads,trials,operations_per_trial,median_ops_per_second,"
           "mean_ops_per_second,stddev_ops_per_second,p50_sampled_latency_ns,"
           "p95_sampled_latency_ns,p99_sampled_latency_ns\n";

    const std::vector<Workload> workloads = {
        {"small_churn", 512, {16, 24, 32, 48, 64, 96, 128, 256}},
        {"mixed_sizes", 256, {32, 64, 128, 256, 512, 1024, 2048, 4096,
                               4097, 8192, 16384}},
        {"large_heavy", 32, {4097, 8192, 16384, 65536, 262144, 1048576}}
    };
    const std::vector<std::size_t> thread_counts = {1, 2, 4, 8};

    std::cout << "Allocator V2 benchmark: " << operations_per_thread
              << " generated operations/worker, " << trial_count << " trials\n";
    for (const auto& workload : workloads) {
        for (const std::size_t thread_count : thread_counts) {
            std::vector<std::vector<Operation>> traces;
            traces.reserve(thread_count);
            for (std::size_t t = 0; t < thread_count; ++t) {
                traces.push_back(make_trace(workload, operations_per_thread,
                    0xC0FFEEULL + t * 7919ULL + workload.name.size() * 101ULL));
            }

            std::vector<TrialResult> baseline_trials;
            std::vector<TrialResult> optimized_trials;
            std::vector<TrialResult> system_trials;
            baseline_trials.reserve(trial_count);
            optimized_trials.reserve(trial_count);
            system_trials.reserve(trial_count);

            auto run_baseline = [&] {
                memory_allocator::Allocator allocator({thread_count, 64 * 1024, false});
                return run_trial(traces,
                    [&allocator](std::size_t n) { return allocator.allocate(n); },
                    [&allocator](void* p) { allocator.deallocate(p); });
            };
            auto run_optimized = [&] {
                memory_allocator::Allocator allocator({thread_count, 64 * 1024, true});
                return run_trial(traces,
                    [&allocator](std::size_t n) { return allocator.allocate(n); },
                    [&allocator](void* p) { allocator.deallocate(p); });
            };
            auto run_system = [&] {
                return run_trial(traces,
                    [](std::size_t n) { return std::malloc(n); },
                    [](void* p) { std::free(p); });
            };

            // Rotate trial order to reduce systematic ordering bias.
            for (std::size_t trial = 0; trial < trial_count; ++trial) {
                switch (trial % 3U) {
                    case 0:
                        baseline_trials.push_back(run_baseline());
                        optimized_trials.push_back(run_optimized());
                        system_trials.push_back(run_system());
                        break;
                    case 1:
                        system_trials.push_back(run_system());
                        baseline_trials.push_back(run_baseline());
                        optimized_trials.push_back(run_optimized());
                        break;
                    default:
                        optimized_trials.push_back(run_optimized());
                        system_trials.push_back(run_system());
                        baseline_trials.push_back(run_baseline());
                        break;
                }
            }

            write_row(csv, workload.name, "allocator_v1", thread_count,
                      trial_count, baseline_trials);
            write_row(csv, workload.name, "allocator_v2", thread_count,
                      trial_count, optimized_trials);
            write_row(csv, workload.name, "system_malloc", thread_count,
                      trial_count, system_trials);
        }
    }
    std::cout << "CSV written to " << output << '\n';
    return 0;
}
