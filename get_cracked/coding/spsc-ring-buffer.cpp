// Implement a fixed-capacity FIFO for the memory simulator from ring-buffer.cpp.
// One producer calls push and one consumer calls pop. They may run concurrently.
// The queue is constructed before either thread starts and outlives both.
//
// Capacity is the number of usable slots. A zero-capacity queue is always empty
// and rejects every push. Store requests by value in a preallocated ring.
// push(request): append and return true, or return false if full.
// pop(): remove and return the oldest request, or return std::nullopt if empty.
// A failed operation leaves the queue unchanged. Each call must take O(1) work
// without allocating, locking a mutex, or waiting for the other thread.
//
// Use C++ atomics for synchronization. Be ready to explain when the consumer
// can safely read a slot and when the producer can safely reuse it.
//
// Build: c++ -std=c++20 -O2 -pthread spsc-ring-buffer.cpp -o /tmp/spsc-ring
// Run:   /tmp/spsc-ring

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <optional>
#include <thread>
#include <vector>

struct MemoryRequest {
	std::uint64_t address;
	std::size_t byte_count;

	bool operator==(const MemoryRequest&) const = default;
};

class SpscRequestQueue {
public:
	explicit SpscRequestQueue(std::size_t capacity)
	  : queue_(capacity),
	    size_ {0},
	    capacity_ {capacity} {}

	bool push(MemoryRequest request) {
		// when producer and consumer slot overlaps, we need to ensure acquire semantics of the
		// consumers read of the previous value before overwriting
		if (size_.load(std::memory_order_acquire) == capacity_) return false;

		queue_.at(end_) = std::move(request);
		end_            = (end_ + 1) % capacity_;
		// publish size increment and the slot overwriting
		size_.fetch_add(1, std::memory_order_release);
		return true;
	}

	std::optional<MemoryRequest> pop() {
		// acquire produers published write (size and slot)
		if (size_.load(std::memory_order_acquire) == 0) return std::nullopt;

		auto res = std::move(queue_.at(start_));
		start_   = (start_ + 1) % capacity_;
		// when consumer producer slot overlaps, need to ensure old slot value is read instead of new
		// slot written by producer
		size_.fetch_sub(1, std::memory_order_release);
		return res;
	}

private:
	static constexpr std::size_t cache_line_size {64};
	std::vector<MemoryRequest> queue_ {};
	std::atomic<std::size_t> size_ {};
	// start and end dont need to be atomic becasue only a single thread modifies them, only consumer
	// modifies start and only producer modifies end
	const std::size_t capacity_ {};
	alignas(cache_line_size) std::size_t start_ {};
	alignas(cache_line_size) std::size_t end_ {};
};

void check(bool condition, const char* message) {
	if (!condition) {
		std::cerr << "FAIL: " << message << '\n';
		std::exit(1);
	}
}

int main() {
	const MemoryRequest a {64, 4}, b {128, 8}, c {256, 16}, d {512, 32};

	SpscRequestQueue zero(0);
	check(!zero.push(a) && !zero.pop(), "zero capacity");

	SpscRequestQueue one(1);
	check(!one.pop(), "initially empty");
	check(one.push(a), "capacity one accepts one request");
	check(!one.push(b), "full queue rejects push");
	check(one.pop() == a, "rejected push preserves oldest request");
	check(one.push(b) && one.pop() == b, "reuse a single slot");

	SpscRequestQueue three(3);
	check(three.push(a) && three.push(b) && three.push(c), "three usable slots");
	check(!three.push(d), "reject fourth request");
	check(three.pop() == a && three.push(d), "refill after one pop");
	check(three.pop() == b && three.pop() == c && three.pop() == d, "FIFO across wraparound");
	check(!three.pop(), "empty after draining");

	SpscRequestQueue shared(7);
	constexpr std::size_t count = 100000;
	auto request                = [](std::size_t i) -> MemoryRequest { return {i * 64, 1 + i % 63}; };
	const auto deadline         = std::chrono::steady_clock::now() + std::chrono::seconds(10);

	std::thread producer([&] {
		for (std::size_t i = 0; i < count; ++i) {
			while (!shared.push(request(i))) {
				check(std::chrono::steady_clock::now() < deadline, "producer timed out");
				std::this_thread::yield();
			}
		}
	});

	for (std::size_t i = 0; i < count; ++i) {
		auto item = shared.pop();
		while (!item) {
			check(std::chrono::steady_clock::now() < deadline, "consumer timed out");
			std::this_thread::yield();
			item = shared.pop();
		}
		check(*item == request(i), "concurrent transfer preserves order and both fields");
	}
	producer.join();
	check(!shared.pop(), "no extra requests");
	std::cout << "All tests passed\n";
}
