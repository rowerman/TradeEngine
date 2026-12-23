#include "te/net/version.h"

#include <atomic>
#include <iostream>
#include <string>
#include <thread>
#include <vector>

int main() {
    static_assert(te::net::kVersionMajor == 0, "Unexpected major version");
    static_assert(te::net::kVersionMinor == 1, "Unexpected minor version");
    static_assert(te::net::kVersionPatch == 0, "Unexpected patch version");

    std::atomic<int> sum{0};
    std::vector<std::thread> workers;
    for (int value = 1; value <= 4; ++value) {
        workers.emplace_back([&sum, value] {
            sum.fetch_add(value, std::memory_order_relaxed);
        });
    }
    for (auto& worker : workers) {
        worker.join();
    }

    if (sum.load(std::memory_order_relaxed) != 10) {
        std::cerr << "threading check failed\n";
        return 1;
    }

    const std::string version = te::net::Version();
    if (version != te::net::kVersionString) {
        std::cerr << "version mismatch: " << version << '\n';
        return 1;
    }

    std::cout << "te::net " << version << " smoke test passed\n";
    return 0;
}
